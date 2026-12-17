#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "ecad/kicad_cli.h"
#include "ecad/kicad_libs.h"
#include "ecad/session.h"
#include "util/subprocess.h"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;
using nlohmann::json;
using namespace chudware::ecad;

namespace {
struct Fixture {
    fs::path dir = fs::temp_directory_path() /
        ("chudware-kicad-cli-test-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    Fixture() { fs::create_directories(dir); }
    ~Fixture() { std::error_code ec; fs::remove_all(dir, ec); }
    fs::path copy_project(const fs::path& source) {
        const auto target = dir / source.filename();
        fs::copy(source, target, fs::copy_options::recursive);
        return target;
    }
};

std::string contents(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.good());
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Every system's KiCad package puts the demos beside its symbol libraries.
fs::path demos() {
    return fs::path(kicad_libs::detect().symbol_dir).parent_path() / "demos";
}

bool available(const fs::path& demo) {
    if (!kicad_libs::detect().found || !fs::exists(demo)) {
        MESSAGE("KiCad CLI or installed KiCad demo unavailable; skipping integration case");
        return false;
    }
    return true;
}

struct SessionGuard {
    std::string id;
    explicit SessionGuard(const fs::path& path)
        : id(ecad_open(path.string()).at("doc_id").get<std::string>()) {}
    ~SessionGuard() { if (!id.empty()) ecad_close(id); }
};
}  // namespace

TEST_CASE("KiCad status identifies the installed CLI") {
    const json status = ecad_kicad_status();
    REQUIRE(status.contains("found"));
    if (!status["found"].get<bool>()) return;
    CHECK(status["version"].get<std::string>().rfind("10.", 0) == 0);
    CHECK_FALSE(status["cli"].get<std::string>().empty());
    CHECK(status["libraries"]["symbol"].is_number());
    CHECK(status["libraries"]["footprint"].is_number());
}

TEST_CASE("fabrication refuses touching saved pours before running KiCad") {
    Fixture fixture;
    const auto path = fixture.dir / "short.kicad_pcb";
    std::ofstream(path) << R"((kicad_pcb (version 20260206) (generator "pcbnew")
      (general (thickness 1.6)) (layers (0 "F.Cu" signal) (2 "B.Cu" signal))
      (zone (net "GND") (layer "F.Cu")
        (polygon (pts (xy 0 0) (xy 4 0) (xy 4 4) (xy 0 4)))
        (filled_polygon (layer "F.Cu") (pts (xy 0 0) (xy 4 0) (xy 4 4) (xy 0 4))))
      (zone (net "VCC") (layer "F.Cu")
        (polygon (pts (xy 4 0) (xy 8 0) (xy 8 4) (xy 4 4)))
        (filled_polygon (layer "F.Cu") (pts (xy 4 0) (xy 8 0) (xy 8 4) (xy 4 4))))))";
    SessionGuard board(path);
    for (const char* kind : {"gerber", "odb", "ipc2581"}) {
        try {
            ecad_export({{"doc_id", board.id}, {"kind", kind}});
            FAIL("export accepted a short between filled zones");
        } catch (const OpError& e) {
            CHECK(e.code == "invalid_op");
            CHECK(std::string(e.what()).find("touch on different nets") != std::string::npos);
        }
    }
}

TEST_CASE("KiCad BOM keeps the manufacturer part number for each populated reference") {
    if (!kicad_libs::detect().found) {
        MESSAGE("KiCad CLI unavailable; skipping BOM integration case");
        return;
    }
    Fixture fixture;
    const auto created = ecad_new("sch", "Parts");
    const auto id = created.at("doc_id").get<std::string>();
    auto resistor = [](int n, json fields) {
        return json{{"op", "sch_add_symbol"}, {"libid", "Device:R"},
                    {"ref", "R" + std::to_string(n)}, {"value", "1k"},
                    {"footprint", "Resistor_SMD:R_0603_1608Metric"},
                    {"pos", {10 * n, 10}}, {"fields", fields}, {"dnp", n == 4}};
    };
    const auto changed = ecad_apply_ops(id, created.at("revision").get<long>(),
        json::array({resistor(1, {{"MPN", "SERIES-A"}}), resistor(2, {{"mpn", "SERIES-B"}}),
                     resistor(3, {{"MpN", "TEST,C"}}), resistor(4, {{"MPN", "OMIT"}})}));
    json request{{"doc_id", id}, {"kind", "bom"}};
    const auto result = ecad_export(request);
    const auto csv = result.at("files").at(0).at("content").get<std::string>();
    CHECK(csv.find(R"("Refs","Value","Footprint","Qty","DNP","MPN")") != std::string::npos);
    CHECK(csv.find(R"("R1","1k","Resistor_SMD:R_0603_1608Metric","1","","SERIES-A")") != std::string::npos);
    CHECK(csv.find(R"("R2","1k","Resistor_SMD:R_0603_1608Metric","1","","SERIES-B")") != std::string::npos);
    CHECK(csv.find(R"("TEST,C")") != std::string::npos);
    CHECK(csv.find("OMIT") == std::string::npos);

    const auto path = fixture.dir / "bom.csv";
    request["path"] = path.u8string();
    ecad_export(request);
    CHECK(contents(path) == csv);
    ecad_apply_ops(id, changed.at("revision").get<long>(),
        json::array({resistor(5, {{"MPN", "A"}, {"mpn", "B"}})}));
    CHECK_THROWS_AS(ecad_export(request), OpError);
    CHECK(contents(path) == csv);
    ecad_close(id);
}

TEST_CASE("KiCad DRC parses violations and converts positions to document coordinates") {
    const fs::path demo = demos() / "ecc83";
    if (!available(demo / "ecc83-pp.kicad_pcb")) return;
    Fixture fixture;
    const auto project = fixture.copy_project(demo);
    const auto board = project / "ecc83-pp.kicad_pcb";
    const auto before = contents(board);
    SessionGuard session(board);
    const json checked = ecad_kicad_check(session.id);
    CHECK(checked["kind"] == "drc");
    REQUIRE(checked["violations"].is_array());
    REQUIRE_FALSE(checked["violations"].empty());
    CHECK(checked["parity"].is_array());
    CHECK(checked["unconnected"].is_array());

    const auto report = fixture.dir / "native-drc.json";
    const auto process = chudware::util::run_process({kicad_libs::detect().cli, "pcb", "drc",
        "--refill-zones", "--schematic-parity", "--format", "json", "--units", "mm", "-o",
        report.string(), board.string()});
    REQUIRE(process.error.empty());
    REQUIRE(process.exit_code == 0);
    const json native = json::parse(contents(report));
    bool compared = false;
    for (const auto& violation : native["violations"]) {
        for (const auto& item : violation["items"]) {
            if (!item.contains("pos") || !item["pos"].contains("x") || !item["pos"].contains("y")) continue;
            for (const auto& mapped : checked["violations"]) {
                if (mapped["type"] != violation["type"]) continue;
                for (const auto& mapped_item : mapped["items"]) {
                    if (mapped_item["uuid"] != item["uuid"]) continue;
                    REQUIRE(mapped_item["xy"].is_array());
                    CHECK(mapped_item["xy"][0].get<double>() == doctest::Approx(item["pos"]["x"].get<double>()));
                    CHECK(mapped_item["xy"][1].get<double>() == doctest::Approx(-item["pos"]["y"].get<double>()));
                    compared = true;
                    break;
                }
                if (compared) break;
            }
            if (compared) break;
        }
        if (compared) break;
    }
    CHECK(compared);
    CHECK(contents(board) == before);
}

TEST_CASE("dirty PCB checks use unsaved project design rules") {
    const fs::path demo = demos() / "ecc83";
    if (!available(demo / "ecc83-pp.kicad_pcb")) return;
    Fixture fixture;
    const auto project = fixture.copy_project(demo);
    const auto board = project / "ecc83-pp.kicad_pcb";
    const auto project_file = project / "ecc83-pp.kicad_pro";
    const auto board_before = contents(board);
    const auto project_before = contents(project_file);
    SessionGuard session(board);
    const long revision = session_file_info(session.id, false).at("revision").get<long>();
    ecad_apply_ops(session.id, revision,
                   json::array({{{"op", "pcb_set_rules"}, {"patch", {{"track_width_min", 2.0}}}}}));
    const auto report = ecad_kicad_check(session.id);
    bool narrow_tracks = false;
    for (const auto& violation : report["violations"])
        if (violation.value("type", std::string()) == "track_width") narrow_tracks = true;
    CHECK(narrow_tracks);
    CHECK(contents(board) == board_before);
    CHECK(contents(project_file) == project_before);
}

TEST_CASE("KiCad ERC reports violations from a sallen-key project") {
    const fs::path demo = demos() / "simulation" / "sallen_key";
    if (!available(demo / "sallen_key.kicad_sch")) return;
    Fixture fixture;
    const auto project = fixture.copy_project(demo);
    // A broken project library is a real ERC issue, not a fabricated check result.
    fs::remove(project / "sallen_key_schlib.kicad_sym");
    SessionGuard session(project / "sallen_key.kicad_sch");
    const json checked = ecad_kicad_check(session.id);
    CHECK(checked["kind"] == "erc");
    REQUIRE_FALSE(checked["violations"].empty());
    CHECK(checked["counts"]["warning"].get<int>() > 0);
    const auto& first = checked["violations"][0];
    CHECK(first["description"].is_string());
    CHECK(first["type"].is_string());
    REQUIRE_FALSE(first["items"].empty());
    REQUIRE(first["items"][0]["xy"].is_array());
    CHECK(first["items"][0]["xy"][1].get<double>() < 0.0);
}

TEST_CASE("KiCad exports Gerbers and a SPICE deck without implicit project writes") {
    const fs::path ecc = demos() / "ecc83";
    const fs::path sallen = demos() / "simulation" / "sallen_key";
    if (!available(ecc / "ecc83-pp.kicad_pcb") || !available(sallen / "sallen_key.kicad_sch")) return;
    Fixture fixture;
    const auto board_project = fixture.copy_project(ecc);
    const auto sch_project = fixture.copy_project(sallen);
    SessionGuard board(board_project / "ecc83-pp.kicad_pcb");
    SessionGuard schematic(sch_project / "sallen_key.kicad_sch");
    const auto output = fixture.dir / "gerbers";
    const json gerber = ecad_export({{"doc_id", board.id}, {"kind", "gerber"}, {"path", output.string()}});
    REQUIRE(gerber["paths"].is_array());
    REQUIRE_FALSE(gerber["paths"].empty());
    bool copper = false;
    for (const auto& path : gerber["paths"]) {
        const fs::path file = path.get<std::string>();
        CHECK(fs::is_regular_file(file));
        if (file.extension() == ".gbr" || file.extension() == ".gtl") copper = true;
    }
    CHECK(copper);
    const auto before = contents(sch_project / "sallen_key.kicad_sch");
    const json spice = ecad_export({{"doc_id", schematic.id}, {"kind", "spice"}});
    CHECK(spice["paths"].empty());
    REQUIRE(spice["files"].size() == 1);
    CHECK(spice["files"][0]["content"].get<std::string>().find(".end") != std::string::npos);
    CHECK(spice["files"][0]["content"].get<std::string>().find(
              (sch_project / "ad8051.lib").generic_u8string()) != std::string::npos);
    CHECK(contents(sch_project / "sallen_key.kicad_sch") == before);
}

TEST_CASE("dirty KiCad copies preserve project-relative libraries and simulation models") {
    const fs::path demo = demos() / "simulation" / "sallen_key";
    if (!available(demo / "sallen_key.kicad_sch")) return;
    Fixture fixture;
    const auto project = fixture.copy_project(demo);
    const auto schematic = project / "sallen_key.kicad_sch";
    const auto before = contents(schematic);
    SessionGuard session(schematic);
    const auto revision = session_file_info(session.id).at("revision").get<long>();
    ecad_apply_ops(session.id, revision,
                   json::array({{{"op", "sch_add_text"}, {"pos", json::array({0, 0})},
                                 {"text", "temporary session edit"}}}));
    REQUIRE(session_file_info(session.id)["dirty"] == true);
    const json checked = ecad_kicad_check(session.id);
    for (const auto& v : checked["violations"])
        CHECK(v.value("description", std::string()).find("sallen_key_schlib' was not found") == std::string::npos);
    const json spice = ecad_export({{"doc_id", session.id}, {"kind", "spice"}});
    REQUIRE(spice["files"].size() == 1);
    CHECK(spice["files"][0]["content"].get<std::string>().find(".end") != std::string::npos);
    CHECK(spice["files"][0]["content"].get<std::string>().find(
              (project / "ad8051.lib").generic_u8string()) != std::string::npos);
    CHECK(contents(schematic) == before);
}

TEST_CASE("generated STEP requires a bound KiCad board") {
    const auto created = ecad_new("pcb", "Unsaved");
    const auto id = created.at("doc_id").get<std::string>();
    try {
        ecad_kicad_step(id, json::object());
        FAIL("unbound board was accepted");
    } catch (const OpError& error) {
        CHECK(error.code == "needs_path");
    }
    ecad_close(id);
}

TEST_CASE("board STEP defaults beside the bound KiCad board") {
    if (!kicad_libs::detect().found) return;
    Fixture fixture;
    const auto board = fixture.dir / "physical.kicad_pcb";
    const auto created = ecad_new("pcb", "physical", board.string());
    const auto id = created.at("doc_id").get<std::string>();
    const json outline = {{{"type", "line"}, {"p1", {0, 0}}, {"p2", {20, 0}}},
                          {{"type", "line"}, {"p1", {20, 0}}, {"p2", {20, 20}}},
                          {{"type", "line"}, {"p1", {20, 20}}, {"p2", {0, 20}}},
                          {{"type", "line"}, {"p1", {0, 20}}, {"p2", {0, 0}}}};
    ecad_apply_ops(id, created.at("revision").get<long>(),
                   json::array({{{"op", "pcb_set_outline"}, {"closed", true}, {"shapes", outline}}}));
    ecad_save(id, "");
    const auto result = ecad_kicad_step(id, json::object());
    const fs::path expected = fixture.dir / "physical.step";
    CHECK(fs::path(result.at("step_path").get<std::string>()) == fs::absolute(expected));
    REQUIRE(fs::is_regular_file(expected));
    CHECK(contents(expected).find("ISO-10303-21") != std::string::npos);
    const auto custom = fixture.dir / "custom.step";
    const auto selected = ecad_kicad_step(id, json{{"path", custom.string()}});
    CHECK(fs::path(selected.at("step_path").get<std::string>()) == fs::absolute(custom));
    CHECK(fs::is_regular_file(custom));
    ecad_close(id);
}

TEST_CASE("KiCad output refuses an existing destination symlink") {
    const fs::path demo = demos() / "simulation" / "sallen_key";
    if (!available(demo / "sallen_key.kicad_sch")) return;
    Fixture fixture;
    const auto project = fixture.copy_project(demo);
    SessionGuard session(project / "sallen_key.kicad_sch");
    const auto marker = fixture.dir / "protected";
    { std::ofstream file(marker); file << "not an export"; }
    const auto target = fixture.dir / "output.net";
    std::error_code error;
    fs::create_symlink(marker, target, error);
    if (error) {
        MESSAGE("Symbolic-link creation unavailable: ", error.message());
        return;
    }
    CHECK_THROWS_AS(ecad_export({{"doc_id", session.id}, {"kind", "netlist"},
                                 {"path", target.string()}}), OpError);
    CHECK(contents(marker) == "not an export");
}

TEST_CASE("pours from KiCad are refilled by KiCad, keeping their priorities and the file") {
    const fs::path demo = demos() / "stickhub";
    if (!available(demo / "StickHub.kicad_pcb")) return;
    Fixture fixture;
    const auto board = fixture.copy_project(demo) / "StickHub.kicad_pcb";
    const auto before = contents(board);
    const auto opened = ecad_open(board.string());
    const auto id = opened.at("doc_id").get<std::string>();
    const auto filled = ecad_fill_zones(id, nullptr, -1);
    ecad_close(id);
    const auto& zones = opened["tree"]["zones"];
    const auto& poured = filled["tree"]["zones"];
    REQUIRE(zones.size() == poured.size());
    REQUIRE(!zones.empty());
    for (std::size_t i = 0; i < zones.size(); ++i) {
        CAPTURE(i);
        CHECK(poured[i]["net"] == zones[i]["net"]);
        CHECK(poured[i]["filled_polys"].empty() == zones[i]["filled_polys"].empty());
    }
    CHECK(filled["fill_summary"]["zones_filled"].get<int>() > 0);
    CHECK(contents(board) == before);
}

TEST_CASE("KiCad agrees that two overlapping pours are apart, and refills them the same way") {
    if (!ecad_kicad_status().value("found", false)) return;
    Fixture fixture;
    const auto created = ecad_new("pcb", "Pours");
    const auto id = created.at("doc_id").get<std::string>();
    json doc = ecad_session_doc(id);
    doc["nets"] = json::array({{{"name", "VCC"}, {"class", "default"}}, {{"name", "GND"}, {"class", "default"}}});
    doc["outline"] = {{"closed", true}, {"shapes", json::array({{{"type", "rect"}, {"p1", {0, 0}}, {"p2", {40, 30}}}})}};
    auto revision = ecad_swap_doc(id, doc, created.at("revision").get<long>(), json::array()).at("revision").get<long>();
    auto zone = [](const char* net, double x0, double y0, double x1, double y1) {
        return json{{"op", "pcb_add_zone"}, {"net", net}, {"layer", "F.Cu"},
                    {"polygon", {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}}};
    };
    ecad_apply_ops(id, revision, json::array({zone("VCC", 10, 10, 20, 20), zone("GND", 1, 1, 39, 29)}));
    const auto native = ecad_fill_zones(id, nullptr, -1);
    CHECK(native["fill_summary"]["zones_filled"] == 2);
    const auto clean = [](const std::string& doc_id) {
        // Keep the report alive: a range-for over a member of a temporary dangles.
        const json report = ecad_kicad_check(doc_id);
        for (const auto& violation : report["violations"]) {
            CAPTURE(violation.dump());
            CHECK(violation.value("type", std::string()) != "clearance");
            CHECK(violation.value("type", std::string()) != "shorting_items");
            CHECK(violation.value("type", std::string()) != "zones_intersect");
        }
    };
    clean(id);
    const auto board = fixture.dir / "pours.kicad_pcb";
    ecad_save(id, board.string());
    ecad_close(id);

    SessionGuard session(board);
    const auto refilled = ecad_fill_zones(session.id, nullptr, -1);
    CHECK(refilled["fill_summary"]["zones_filled"] == 2);
    clean(session.id);
}

TEST_CASE("each pour gets its own copper back from KiCad, whatever order KiCad saves") {
    auto zone = [](const char* uuid, const char* net, double x, double fill) {
        return json{{"uuid", uuid}, {"net", net}, {"layer", "F.Cu"},
                    {"polygon", {{x, 0}, {x + 4, 0}, {x + 4, 4}, {x, 4}}},
                    {"filled_polys", {{{x, fill}, {x + 4, fill}, {x + 4, 4}}}}};
    };
    const json zones = json::array({zone("a", "GND", 0, 0), zone("b", "GND", 10, 0), zone("c", "VCC", 20, 0)});
    const json poured = json::array({zone("a", "GND", 0, 1), zone("b", "GND", 10, 1), zone("c", "VCC", 20, 1)});

    SUBCASE("another order") {
        CHECK(match_kicad_fills(zones, json::array({poured[2], poured[0], poured[1]})) == poured);
    }
    SUBCASE("two pours swapped on one net and layer") {
        CHECK(match_kicad_fills(zones, json::array({poured[1], poured[0], poured[2]})) == poured);
    }
    SUBCASE("swapped, with ids KiCad had to make up") {
        json plain = zones, renamed = json::array({poured[1], poured[0], poured[2]});
        for (auto& item : plain) item.erase("uuid");
        for (auto& item : renamed) item["uuid"] = "new-" + item["uuid"].get<std::string>();
        const json matched = match_kicad_fills(plain, renamed);
        for (std::size_t i = 0; i < poured.size(); ++i)
            CHECK(matched[i]["filled_polys"] == poured[i]["filled_polys"]);
    }
    SUBCASE("a pour that is missing or new is an error") {
        CHECK_THROWS_AS(match_kicad_fills(zones, json::array({poured[0], poured[1]})), OpError);
        CHECK_THROWS_AS(match_kicad_fills(json::array({zones[0]}), poured), OpError);
        CHECK_THROWS_AS(match_kicad_fills(zones, json::array({poured[0], poured[1], zone("d", "VCC", 30, 1)})), OpError);
    }
}

TEST_CASE("a refill keeps every layer of a KiCad plane and clears a new via of another net") {
    if (!ecad_kicad_status().value("found", false)) return;
    Fixture fixture;
    const auto path = fixture.dir / "planes.kicad_pcb";
    std::string fills;
    for (const char* layer : {"F.Cu", "In1.Cu", "In2.Cu", "B.Cu"})
        fills += "(filled_polygon (layer \"" + std::string(layer) +
                 "\") (pts (xy 1 1) (xy 39 1) (xy 39 29) (xy 1 29)))";
    std::ofstream(path) << R"((kicad_pcb (version 20260206) (generator "pcbnew") (general (thickness 1.6))
      (layers (0 "F.Cu" signal) (4 "In1.Cu" signal) (6 "In2.Cu" signal) (2 "B.Cu" signal) (25 "Edge.Cuts" user))
      (gr_rect (start 0 0) (end 40 30) (stroke (width 0.1) (type solid)) (fill no) (layer "Edge.Cuts") (uuid "cccccccc-0000-4000-8000-000000000001"))
      (via (at 10 15) (size 0.8) (drill 0.4) (layers "F.Cu" "B.Cu") (net "GND") (uuid "cccccccc-0000-4000-8000-000000000002"))
      (via (at 30 5) (size 0.8) (drill 0.4) (layers "F.Cu" "B.Cu") (net "VCC") (uuid "cccccccc-0000-4000-8000-000000000003"))
      (zone (net "GND") (layers "F.Cu" "In1.Cu" "In2.Cu" "B.Cu") (uuid "cccccccc-0000-4000-8000-000000000004") (hatch edge 0.5)
        (connect_pads (clearance 0.3)) (min_thickness 0.25) (fill yes (thermal_gap 0.3) (thermal_bridge_width 0.3))
        (polygon (pts (xy 1 1) (xy 39 1) (xy 39 29) (xy 1 29))) )" + fills + R"()
      (zone (net "") (layers "F.Cu" "B.Cu") (uuid "cccccccc-0000-4000-8000-000000000005") (hatch edge 0.5)
        (connect_pads (clearance 0)) (min_thickness 0.25)
        (keepout (tracks allowed) (vias allowed) (pads allowed) (copperpour not_allowed) (footprints allowed))
        (fill (thermal_gap 0.3) (thermal_bridge_width 0.3)) (polygon (pts (xy 30 20) (xy 36 20) (xy 36 26))))))";
    SessionGuard session(path);
    const long revision = ecad_open(path.string()).at("revision").get<long>();
    ecad_apply_ops(session.id, revision, json::array({{{"op", "pcb_add_via"}, {"net", "VCC"}, {"at", {20, -15}},
        {"diameter", 0.8}, {"drill", 0.4}, {"layers", {"F.Cu", "B.Cu"}}}}));
    const auto filled = ecad_fill_zones(session.id, nullptr, -1);
    CHECK(filled["fill_summary"]["zones"] == 4);
    CHECK(filled["fill_summary"]["zones_filled"] == 4);
    CAPTURE(filled.value("warnings", json()).dump());
    CHECK(filled.value("warnings", json::array()).empty());
    for (const auto& item : filled["compile"]["drc"]) {
        CAPTURE(item.dump());
        CHECK(item["rule"] != "zone_clearance");
    }
    ecad_save(session.id, path.string());
    const auto saved = contents(path);
    for (const char* layer : {"F.Cu", "In1.Cu", "In2.Cu", "B.Cu"}) {
        CAPTURE(layer);
        bool copper = false;
        for (auto at = saved.find("(filled_polygon"); at != std::string::npos; at = saved.find("(filled_polygon", at + 1))
            copper = copper || saved.find("(layer \"" + std::string(layer) + "\")", at) < saved.find("(pts", at);
        CHECK(copper);
    }
    CHECK(saved.find("(keepout") != std::string::npos);
    const json report = ecad_kicad_check(session.id);
    for (const auto& item : report["violations"]) {
        CAPTURE(item.dump());
        CHECK(item.value("type", std::string()) != "clearance");
        CHECK(item.value("type", std::string()) != "shorting_items");
    }
}

TEST_CASE("a narrow pour added to a KiCad board keeps its copper through edits, undo and redo") {
    if (!ecad_kicad_status().value("found", false)) return;
    Fixture fixture;
    const auto path = fixture.dir / "strip.kicad_pcb";
    std::ofstream(path) << R"((kicad_pcb (version 20260206) (generator "pcbnew") (general (thickness 1.6))
      (layers (0 "F.Cu" signal) (2 "B.Cu" signal) (25 "Edge.Cuts" user))
      (gr_rect (start 0 0) (end 40 30) (stroke (width 0.1) (type solid)) (fill no) (layer "Edge.Cuts") (uuid "dddddddd-0000-4000-8000-000000000001"))
      (via (at 10 15) (size 0.8) (drill 0.4) (layers "F.Cu" "B.Cu") (net "GND") (uuid "dddddddd-0000-4000-8000-000000000002"))
      (via (at 20.4 10.25) (size 0.4) (drill 0.2) (layers "F.Cu" "B.Cu") (net "VCC") (uuid "dddddddd-0000-4000-8000-000000000003"))
      (zone (net "GND") (layer "F.Cu") (uuid "dddddddd-0000-4000-8000-000000000004") (hatch edge 0.5)
        (connect_pads (clearance 0.3)) (min_thickness 0.25) (fill yes (thermal_gap 0.3) (thermal_bridge_width 0.3))
        (polygon (pts (xy 1 1) (xy 39 1) (xy 39 29) (xy 1 29)))
        (filled_polygon (layer "F.Cu") (pts (xy 1 1) (xy 39 1) (xy 39 29) (xy 1 29))))))";
    SessionGuard session(path);
    auto revision = [&] { return session_file_info(session.id, false).at("revision").get<long>(); };
    const auto strip = [&] {
        double area = 0;
        const json doc = ecad_session_doc(session.id);
        for (const auto& zone : doc["zones"])
            if (zone["net"] == "VCC")
                for (const auto& ring : zone["filled_polys"])
                    for (std::size_t i = 0; i < ring.size(); ++i) {
                        const auto& a = ring[i];
                        const auto& b = ring[(i + 1) % ring.size()];
                        area += (a[0].get<double>() * b[1].get<double>() - b[0].get<double>() * a[1].get<double>()) / 2;
                    }
        return std::abs(area);
    };
    ecad_apply_ops(session.id, revision(), json::array({{{"op", "pcb_add_zone"}, {"net", "VCC"}, {"layer", "F.Cu"},
        {"polygon", {{20, -10}, {25, -10}, {25, -10.5}, {20, -10.5}}}}}));
    const auto filled = ecad_fill_zones(session.id, nullptr, -1);
    CHECK(filled["fill_summary"]["zones_filled"] == 2);
    const double poured = strip();
    CHECK(poured > 2.4);
    ecad_apply_ops(session.id, revision(), json::array({{{"op", "pcb_add_via"}, {"net", "GND"}, {"at", {5, -5}},
        {"diameter", 0.8}, {"drill", 0.4}, {"layers", {"F.Cu", "B.Cu"}}}}));
    CHECK(strip() == poured);
    ecad_undo(session.id);
    CHECK(strip() == poured);
    ecad_redo(session.id);
    CHECK(strip() == poured);
    // Copper of another net placed into it is still reported.
    const auto hit = ecad_apply_ops(session.id, revision(), json::array({{{"op", "pcb_add_via"}, {"net", "GND"},
        {"at", {23, -10.25}}, {"diameter", 0.4}, {"drill", 0.2}, {"layers", {"F.Cu", "B.Cu"}}}}));
    CHECK(hit["compile"]["drc"].dump().find("zone_clearance") != std::string::npos);
}
