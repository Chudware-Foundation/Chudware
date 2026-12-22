#include <doctest/doctest.h>
#include "util/source_paths.h"
#include <nlohmann/json.hpp>

#include "ecad/dfm.h"
#include "ecad/drc.h"
#include "ecad/kicad.h"
#include "ecad/kicad_libs.h"
#include "ecad/netlist.h"
#include "ecad/ops.h"
#include "ecad/schema.h"
#include "ecad/session.h"
#include "util/subprocess.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using nlohmann::json;
namespace fs = std::filesystem;
namespace ki = chudware::ecad::kicad;
namespace schema = chudware::ecad::schema;

namespace {
std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}
void collect_uuids(const json& value, std::set<std::string>& out) {
    if (value.is_object()) {
        if (value.contains("uuid") && value["uuid"].is_string()) out.insert(value["uuid"].get<std::string>());
        for (const auto& item : value.items()) collect_uuids(item.value(), out);
    } else if (value.is_array()) {
        if (value.size() > 1 && value[0] == "uuid" && value[1].is_string()) out.insert(value[1].get<std::string>());
        for (const auto& item : value) collect_uuids(item, out);
    }
}
// Versions and generators intentionally change when upgrading to KiCad 10.
// Remove only UUIDs minted for formerly UUID-less objects, not imported IDs.
void normalize(json& value, const std::set<std::string>& minted) {
    if (value.is_object()) {
        if (value.contains("uuid") && value["uuid"].is_string() && minted.count(value["uuid"].get<std::string>())) value.erase("uuid");
        if (value.contains("kicad") && value["kicad"].is_object()) {
            value["kicad"].erase("version");
            value["kicad"].erase("generator");
            value["kicad"].erase("generator_version");
        }
        for (auto& item : value.items()) normalize(item.value(), minted);
    } else if (value.is_array()) {
        for (std::size_t i = value.size(); i > 0; --i) {
            auto& item = value[i - 1];
            if (item.is_array() && item.size() > 1 && item[0] == "uuid" && item[1].is_string() &&
                minted.count(item[1].get<std::string>())) value.erase(i - 1);
            else normalize(item, minted);
        }
    }
}
void roundtrip(const fs::path& path) {
    INFO(path.string());
    const bool schematic = path.extension() == ".kicad_sch";
    const std::string input = read_file(path);
    REQUIRE_FALSE(input.empty());
    json original = schematic ? ki::import_kicad_sch(input) : ki::import_kicad_pcb(input);
    std::set<std::string> before, after, minted;
    collect_uuids(original, before);
    ki::assign_uuids(original);
    collect_uuids(original, after);
    for (const auto& id : after) if (!before.count(id)) minted.insert(id);
    const std::string text = schematic ? ki::write_kicad_sch(original) : ki::write_kicad_pcb(original);
    json reimported = schematic ? ki::import_kicad_sch(text) : ki::import_kicad_pcb(text);
    ki::assign_uuids(reimported);
    const std::string second = schematic ? ki::write_kicad_sch(reimported) : ki::write_kicad_pcb(reimported);
    CHECK(text == second);
    normalize(original, minted);
    normalize(reimported, minted);
    CHECK(original == reimported);
}

struct OracleFixture {
    fs::path dir = fs::temp_directory_path() /
        ("chudware-kicad-oracle-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    OracleFixture() { fs::create_directories(dir); }
    ~OracleFixture() { std::error_code ec; fs::remove_all(dir, ec); }
};

std::string tag(const json& node) {
    return node.is_array() && !node.empty() && node[0].is_string() ?
        node[0].get<std::string>() : "";
}

const json* node_child(const json& node, const char* name) {
    if (node.is_array()) for (const auto& item : node)
        if (tag(item) == name) return &item;
    return nullptr;
}

// Ignore export paths/timestamps and file-derived Sheetname/Sheetfile only.
// Compare the entire electrical component/library data and named net nodes.
json schematic_netlist(const fs::path& path) {
    const json root = ki::sexpr_parse(read_file(path));
    json result = json::object();
    for (const char* section : {"components", "libparts", "nets"}) {
        json entries = json::array();
        if (const json* list = node_child(root, section)) {
            for (std::size_t i = 1; i < list->size(); ++i) {
                json entry = (*list)[i];
                if (!entry.is_array()) continue;
                for (std::size_t k = entry.size(); k > 1; --k) {
                    const json& part = entry[k - 1];
                    if (std::string(section) == "nets" && tag(part) == "code") {
                        entry.erase(k - 1);
                        continue;
                    }
                    if (std::string(section) == "components" && tag(part) == "property") {
                        const json* name = node_child(part, "name");
                        if (name && name->size() > 1 &&
                            ((*name)[1] == "Sheetname" || (*name)[1] == "Sheetfile"))
                            entry.erase(k - 1);
                    }
                }
                if (std::string(section) == "nets") {
                    json nodes = json::array();
                    for (std::size_t k = entry.size(); k > 1; --k)
                        if (tag(entry[k - 1]) == "node") {
                            nodes.push_back(entry[k - 1]);
                            entry.erase(k - 1);
                        }
                    std::sort(nodes.begin(), nodes.end());
                    for (auto& node : nodes) entry.push_back(std::move(node));
                }
                entries.push_back(std::move(entry));
            }
        }
        std::sort(entries.begin(), entries.end());
        result[section] = std::move(entries);
    }
    return result;
}

std::vector<std::string> ipc_netlist(const fs::path& path) {
    std::vector<std::string> records;
    std::ifstream in(path, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if ((!line.empty() && line[0] == '3') || line.rfind("P  NNAM", 0) == 0)
            records.push_back(std::move(line));
    }
    std::sort(records.begin(), records.end());
    return records;
}

void add_violation_keys(const json& violations, std::vector<std::string>& keys) {
    if (!violations.is_array()) return;
    for (const auto& violation : violations) {
        std::vector<std::string> positions;
        if (violation.contains("items") && violation["items"].is_array())
            for (const auto& item : violation["items"]) {
                if (!item.contains("pos") || !item["pos"].is_object()) continue;
                const auto& pos = item["pos"];
                if (!pos.contains("x") || !pos["x"].is_number() ||
                    !pos.contains("y") || !pos["y"].is_number()) continue;
                positions.push_back(std::to_string(std::llround(pos["x"].get<double>() * 1000)) +
                                    "," + std::to_string(std::llround(pos["y"].get<double>() * 1000)));
            }
        std::sort(positions.begin(), positions.end());
        std::string key = violation.value("type", std::string());
        for (const auto& pos : positions) key += "|" + pos;
        keys.push_back(std::move(key));
    }
}

std::vector<std::string> violation_multiset(const fs::path& path) {
    const json report = json::parse(read_file(path));
    std::vector<std::string> keys;
    for (const char* name : {"violations", "unconnected_items", "schematic_parity"})
        if (report.contains(name)) add_violation_keys(report[name], keys);
    if (report.contains("sheets") && report["sheets"].is_array())
        for (const auto& sheet : report["sheets"])
            if (sheet.contains("violations")) add_violation_keys(sheet["violations"], keys);
    std::sort(keys.begin(), keys.end());
    return keys;
}

void run_cli(const std::vector<std::string>& args, const fs::path& home) {
    chudware::util::ProcessOptions options;
    options.timeout = std::chrono::seconds(120);
    options.env["HOME"] = home.u8string();
    options.env["XDG_CONFIG_HOME"] = (home / "config").u8string();
    options.env["XDG_CACHE_HOME"] = (home / "cache").u8string();
    const auto result = chudware::util::run_process(args, options);
    INFO(result.output, " ", result.error);
    REQUIRE(result.error.empty());
    REQUIRE_FALSE(result.timed_out);
    REQUIRE(result.exit_code == 0);
}

// Every system's KiCad package puts the demos beside its symbol libraries.
fs::path demos() {
    return fs::path(chudware::ecad::kicad_libs::detect().symbol_dir).parent_path() / "demos";
}

std::vector<fs::path> demo_files() {
    const fs::path root = demos();
    std::vector<fs::path> files{
        root / "simulation/sallen_key/sallen_key.kicad_sch",
        root / "ecc83/ecc83-pp.kicad_sch",
        root / "ecc83/ecc83-pp.kicad_pcb",
        root / "video/video.kicad_pcb"};
    for (const auto& dir : {root / "simulation/subsheets", root / "pic_programmer"}) {
        if (!fs::is_directory(dir)) continue;
        for (const auto& entry : fs::directory_iterator(dir)) {
            const auto ext = entry.path().extension();
            if ((dir.filename() == "subsheets" && ext == ".kicad_sch") ||
                (dir.filename() == "pic_programmer" && ext == ".kicad_pcb")) files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

void compare_cli_oracle(const fs::path& demo, const std::string& cli) {
    OracleFixture fixture;
    const fs::path project = fixture.dir / "project";
    fs::copy(demo.parent_path(), project, fs::copy_options::recursive);
    const fs::path source = project / demo.filename();
    const bool schematic = demo.extension() == ".kicad_sch";
    const fs::path saved = project / ("resaved" + demo.extension().string());
    const auto opened = chudware::ecad::ecad_open(source.u8string());
    const std::string id = opened.at("doc_id").get<std::string>();
    struct CloseSession {
        std::string id;
        ~CloseSession() { chudware::ecad::ecad_close(id); }
    } close{id};
    chudware::ecad::ecad_save(id, saved.u8string());

    const fs::path home = fixture.dir / "home";
    fs::create_directories(home);
    auto check_report = [&](const fs::path& input, const fs::path& output) {
        run_cli({cli, schematic ? "sch" : "pcb", schematic ? "erc" : "drc",
                 "--format", "json", "--units", "mm", "-o", output.u8string(),
                 input.u8string()}, home);
    };
    const fs::path old_report = fixture.dir / "original.json";
    const fs::path new_report = fixture.dir / "resaved.json";
    check_report(source, old_report);
    check_report(saved, new_report);
    const auto before = violation_multiset(old_report);
    const auto after = violation_multiset(new_report);
    std::vector<std::string> removed, added;
    std::set_difference(before.begin(), before.end(), after.begin(), after.end(),
                        std::back_inserter(removed));
    std::set_difference(after.begin(), after.end(), before.begin(), before.end(),
                        std::back_inserter(added));
    INFO("Removed violations: ", json(removed).dump(), "; added: ", json(added).dump());
    CHECK(before == after);

    const fs::path old_netlist = fixture.dir / "original.net";
    const fs::path new_netlist = fixture.dir / "resaved.net";
    if (schematic) {
        for (const auto& pair : {std::make_pair(source, old_netlist), std::make_pair(saved, new_netlist)})
            run_cli({cli, "sch", "export", "netlist", "--format", "kicadsexpr",
                     "-o", pair.second.u8string(), pair.first.u8string()}, home);
        CHECK(schematic_netlist(old_netlist) == schematic_netlist(new_netlist));
    } else {
        for (const auto& pair : {std::make_pair(source, old_netlist), std::make_pair(saved, new_netlist)})
            run_cli({cli, "pcb", "export", "ipcd356", "-o",
                     pair.second.u8string(), pair.first.u8string()}, home);
        const auto old_records = ipc_netlist(old_netlist);
        CHECK_FALSE(old_records.empty());
        CHECK(old_records == ipc_netlist(new_netlist));
    }
}
}

TEST_CASE("KiCad demo files preserve modeled and passthrough content") {
    const fs::path root = demos();
    if (!fs::exists(root)) {
        MESSAGE("KiCad demos are not installed; skipping demo round trips");
        return;
    }
    for (const auto& file : demo_files()) {
        if (fs::exists(file)) roundtrip(file);
        else MESSAGE("KiCad demo not installed: ", file.string());
    }
}

TEST_CASE("KiCad CLI preserves demo violations and electrical netlists after save-as") {
    if (!fs::is_directory(demos())) {
        MESSAGE("KiCad demos are not installed; skipping KiCad CLI oracle");
        return;
    }
    const auto install = chudware::ecad::kicad_libs::detect();
    if (!install.found || install.cli.empty()) {
        MESSAGE("kicad-cli is not installed; skipping KiCad CLI oracle");
        return;
    }
    for (const auto& file : demo_files()) {
        if (!fs::exists(file)) {
            MESSAGE("KiCad demo not installed: ", file.string());
            continue;
        }
        INFO(file.string());
        compare_cli_oracle(file, install.cli);
    }
}

TEST_CASE("native operation documents write KiCad 10 schematic and board structures") {
    json sch = schema::new_schematic("Native");
    const json sch_ops = json::array({
        {{"op", "sch_add_symbol"}, {"libid", "Device:R"}, {"ref", "R1"}, {"value", "10k"}, {"pos", {0, 0}}},
        {{"op", "sch_add_symbol"}, {"libid", "Device:C"}, {"ref", "C1"}, {"value", "100n"}, {"pos", {10, 0}}},
        {{"op", "sch_add_wire"}, {"pts", {{0, 0}, {10, 0}}}},
        {{"op", "sch_add_label"}, {"text", "SIGNAL"}, {"scope", "global"}, {"pos", {0, 0}}},
        {{"op", "sch_add_power"}, {"net", "GND"}, {"pos", {10, 0}}}});
    sch = chudware::ecad::apply_ops(sch, sch_ops)["doc"];
    ki::assign_uuids(sch);
    const std::string sch_text = ki::write_kicad_sch(sch);
    CHECK(ki::sexpr_parse(sch_text)[0] == "kicad_sch");
    CHECK(sch_text.find("(version 20260306)") != std::string::npos);
    const json sch_again = ki::import_kicad_sch(sch_text);
    CHECK(sch_again["symbols"].size() == 2);
    CHECK(sch_again["wires"].size() == 1);
    CHECK(sch_again["power"].size() == 1);

    json board = schema::new_board("Native");
    const json pad = {{"id", "p1"}, {"number", "1"}, {"pos", {0, 0}}, {"angle", 0},
                      {"shape", "circle"}, {"size", {1.5, 1.5}}, {"type", "smd"},
                      {"layers", {"F.Cu", "F.Paste", "F.Mask"}}, {"drill", nullptr}, {"net", "GND"}};
    const json board_ops = json::array({
        {{"op", "pcb_set_outline"}, {"closed", true}, {"shapes", {
            {{"type", "line"}, {"p1", {0, 0}}, {"p2", {20, 0}}},
            {{"type", "line"}, {"p1", {20, 0}}, {"p2", {20, 20}}},
            {{"type", "line"}, {"p1", {20, 20}}, {"p2", {0, 20}}},
            {{"type", "line"}, {"p1", {0, 20}}, {"p2", {0, 0}}}}}},
        {{"op", "pcb_add_footprint"}, {"fpid", "Test:OnePad"}, {"ref", "U1"}, {"pos", {5, 5}}, {"pads", {pad}}},
        {{"op", "pcb_add_track"}, {"layer", "F.Cu"}, {"net", "GND"}, {"p1", {5, 5}}, {"p2", {10, 5}}},
        {{"op", "pcb_add_via"}, {"net", "GND"}, {"at", {10, 5}}},
        {{"op", "pcb_add_zone"}, {"net", "GND"}, {"layer", "F.Cu"}, {"priority", 3},
         {"polygon", {{1, 1}, {19, 1}, {19, 19}, {1, 19}}}}});
    board = chudware::ecad::apply_ops(board, board_ops)["doc"];
    ki::assign_uuids(board);
    const std::string pcb_text = ki::write_kicad_pcb(board);
    CHECK(ki::sexpr_parse(pcb_text)[0] == "kicad_pcb");
    CHECK(pcb_text.find("(version 20260206)") != std::string::npos);
    const json board_again = ki::import_kicad_pcb(pcb_text);
    CHECK(board_again["footprints"].size() == 1);
    CHECK(board_again["footprints"][0]["pads"][0]["net"] == "GND");
    CHECK(board_again["tracks"].size() == 1);
    CHECK(board_again["vias"].size() == 1);
    CHECK(board_again["zones"].size() == 1);
    CHECK(board_again["zones"][0]["priority"] == 3);
    const auto install = chudware::ecad::kicad_libs::detect();
    if (install.found && !install.cli.empty()) {
        OracleFixture fixture;
        const fs::path sch_file = fixture.dir / "native.kicad_sch";
        const fs::path pcb_file = fixture.dir / "native.kicad_pcb";
        { std::ofstream file(sch_file); file << sch_text; }
        { std::ofstream file(pcb_file); file << pcb_text; }
        run_cli({install.cli, "sch", "erc", "--format", "json", "-o",
                 (fixture.dir / "sch.json").u8string(), sch_file.u8string()}, fixture.dir);
        run_cli({install.cli, "pcb", "drc", "--format", "json", "-o",
                 (fixture.dir / "pcb.json").u8string(), pcb_file.u8string()}, fixture.dir);
    } else MESSAGE("kicad-cli is not installed; skipping native-file load checks");
}

TEST_CASE("native connected symbols have the same pin connectivity in KiCad") {
    const auto install = chudware::ecad::kicad_libs::detect();
    if (!install.found || install.cli.empty()) {
        MESSAGE("kicad-cli is not installed; skipping connected-symbol oracle");
        return;
    }
    json sch = schema::new_schematic("Divider");
    const json ops = json::array({
        {{"op", "sch_add_symbol"}, {"libid", "Simulation_SPICE:VDC"}, {"ref", "V1"}, {"pos", {0, 25.4}}},
        {{"op", "sch_add_symbol"}, {"libid", "Device:R"}, {"ref", "R1"}, {"pos", {25.4, 25.4}}, {"angle", 90}},
        {{"op", "sch_add_symbol"}, {"libid", "Device:R"}, {"ref", "R2"}, {"pos", {25.4, 0}}, {"angle", 90}},
        {{"op", "sch_connect"}, {"from", {{"sym", "s1"}, {"pin", "1"}}}, {"to", {{"sym", "s2"}, {"pin", "2"}}}},
        {{"op", "sch_connect"}, {"from", {{"sym", "s2"}, {"pin", "1"}}}, {"to", {{"sym", "s3"}, {"pin", "2"}}}},
        {{"op", "sch_connect"}, {"from", {{"sym", "s3"}, {"pin", "1"}}}, {"to", {{"sym", "s1"}, {"pin", "2"}}}}});
    sch = chudware::ecad::apply_ops(sch, ops)["doc"];
    ki::assign_uuids(sch);
    OracleFixture fixture;
    const fs::path path = fixture.dir / "divider.kicad_sch";
    const fs::path netlist_path = fixture.dir / "divider.net";
    { std::ofstream file(path); file << ki::write_kicad_sch(sch); }
    run_cli({install.cli, "sch", "export", "netlist", "--format", "kicadsexpr",
             "-o", netlist_path.u8string(), path.u8string()}, fixture.dir);
    const json netlist = ki::sexpr_parse(read_file(netlist_path));
    const json* nets = node_child(netlist, "nets");
    REQUIRE(nets);
    std::set<std::set<std::string>> connected;
    for (const auto& net : *nets) {
        if (tag(net) != "net") continue;
        std::set<std::string> pins;
        for (const auto& node : net) {
            if (tag(node) != "node") continue;
            const json* ref = node_child(node, "ref");
            const json* pin = node_child(node, "pin");
            if (ref && pin && ref->size() > 1 && pin->size() > 1)
                pins.insert((*ref)[1].get<std::string>() + "." + (*pin)[1].get<std::string>());
        }
        connected.insert(std::move(pins));
    }
    const std::set<std::set<std::string>> expected{
        {"R1.2", "V1.1"}, {"R1.1", "R2.2"}, {"R2.1", "V1.2"}};
    INFO("KiCad connected pin sets: ", json(connected).dump());
    CHECK(connected == expected);
}

TEST_CASE("native PWR_FLAGs keep their library identity and supply net") {
    const json ops = json::array({
        {{"op", "sch_add_power"}, {"net", "VCC"}, {"symbol", "PWR_FLAG"}, {"pos", {0, 0}}},
        {{"op", "sch_add_power"}, {"net", "GND"}, {"symbol", "PWR_FLAG"}, {"pos", {10.16, 0}}},
        {{"op", "sch_add_power"}, {"net", "GND"}, {"pos", {15.24, 0}}}});
    json sch = chudware::ecad::apply_ops(schema::new_schematic("Power"), ops)["doc"];
    ki::assign_uuids(sch);
    REQUIRE(sch["power"].size() == 3);
    CHECK(sch["power"][0]["ref"] == "#FLG01");
    CHECK(sch["power"][1]["ref"] == "#FLG02");
    CHECK(sch["power"][2]["ref"] == "#PWR01");
    const std::string text = ki::write_kicad_sch(sch);
    CHECK(text.find("(lib_id \"power:PWR_FLAG\")") != std::string::npos);
    json reopened = ki::import_kicad_sch(text);
    REQUIRE(reopened["power"].size() == 3);
    CHECK(reopened["power"][0]["symbol"] == "PWR_FLAG");
    CHECK(reopened["power"][0]["net"] == "VCC");
    CHECK(reopened["power"][0]["value"] == "PWR_FLAG");
    CHECK(reopened["power"][1]["symbol"] == "PWR_FLAG");
    CHECK(reopened["power"][1]["net"] == "GND");
    CHECK(reopened["power"][1]["value"] == "PWR_FLAG");
    CHECK_FALSE(reopened["power"][0]["fields"].contains("Chudware.PowerNet"));
    ki::assign_uuids(reopened);
    CHECK(ki::write_kicad_sch(reopened) == text);
}

TEST_CASE("edited modeled values retain KiCad-only children and UUIDs") {
    const std::string text = R"((kicad_sch (version 20250114) (generator "eeschema") (uuid "00000000-0000-4000-8000-000000000001")
        (paper "A4") (lib_symbols) (wire (pts (xy 1 2) (xy 3 4)) (stroke (width 0.3) (type dash))
        (uuid "00000000-0000-4000-8000-000000000002"))))";
    json sch = ki::import_kicad_sch(text);
    const auto id = sch["wires"][0]["uuid"];
    sch["wires"][0]["pts"] = {{2, -3}, {4, -5}};
    ki::assign_uuids(sch);
    const auto updated = ki::import_kicad_sch(ki::write_kicad_sch(sch));
    CHECK(updated["wires"][0]["uuid"] == id);
    CHECK(updated["wires"][0]["pts"] == sch["wires"][0]["pts"]);
    const auto& extra = updated["wires"][0]["kicad_extra"];
    bool dash = false;
    for (const auto& node : extra)
        if (node.is_array() && node.size() && node[0] == "stroke")
            for (const auto& part : node)
                if (part.is_array() && part.size() > 1 && part[0] == "type" && part[1] == "dash") dash = true;
    CHECK(dash);
}

TEST_CASE("KiCad properties preserve typed engineering and simulation data") {
    json sch = schema::new_schematic("Metadata");
    sch = chudware::ecad::apply_ops(sch, json::array({
        {{"op", "sch_add_symbol"}, {"libid", "Device:R"}, {"ref", "R1"},
         {"value", "10k"}, {"pos", {0, 0}},
         {"fields", {{"Sim.Device", "R"}, {"engineering", {{"height", 1.5}}}}},
         {"sim_params", {{"eng", {{"power_w", 0.25}}}, {"waveform", "SIN"}}}}}))["doc"];
    ki::assign_uuids(sch);
    const json reopened_sch = ki::import_kicad_sch(ki::write_kicad_sch(sch));
    REQUIRE(reopened_sch["symbols"].size() == 1);
    CHECK(reopened_sch["symbols"][0]["fields"]["Sim.Device"] == "R");
    CHECK(reopened_sch["symbols"][0]["fields"]["engineering"]["height"] == 1.5);
    CHECK(reopened_sch["symbols"][0]["sim_params"]["eng"]["power_w"] == 0.25);

    json board = schema::new_board("Metadata");
    board["footprints"].push_back({
        {"id", "fp1"}, {"fpid", "Test:NoPads"}, {"ref", "U1"}, {"value", "Controller"},
        {"pos", {5, -5}}, {"angle", 0}, {"side", "top"}, {"pads", json::array()},
        {"graphics", json::array()}, {"libid", "MCU:Controller"}, {"on_board", true},
        {"fields", {{"height", 1.6}, {"eng", {{"package", "qfn"}}}}},
        {"eng_overrides", {{"power_w", {{"typ", 2.0}}}}}});
    board["zones"].push_back({
        {"id", "z1"}, {"net", "GND"}, {"layer", "F.Cu"},
        {"polygon", {{0, 0}, {10, 0}, {10, -10}, {0, -10}}},
        {"filled_polys", {{{1, -1}, {9, -1}, {9, -9}, {1, -9}}}}});
    ki::assign_uuids(board);
    const json reopened_board = ki::import_kicad_pcb(ki::write_kicad_pcb(board));
    REQUIRE(reopened_board["footprints"].size() == 1);
    const json& fp = reopened_board["footprints"][0];
    CHECK(fp["libid"] == "MCU:Controller");
    CHECK(fp["fields"]["height"] == 1.6);
    CHECK(fp["fields"]["eng"]["package"] == "qfn");
    CHECK(fp["on_board"] == true);
    CHECK(fp["eng_overrides"]["power_w"]["typ"] == 2.0);
    REQUIRE(reopened_board["zones"].size() == 1);
    CHECK(reopened_board["zones"][0]["filled_polys"] == board["zones"][0]["filled_polys"]);
}

TEST_CASE("KiCad stackup edits preserve dielectric and copper geometry") {
    json board = schema::new_board("Stackup");
    board["stackup"] = {
        {"copper_layers", 4}, {"thickness", 1.6},
        {"layers", {
            {{"id", "F.Cu"}, {"type", "copper"}, {"thickness", 0.035}},
            {{"id", "pp1"}, {"type", "prepreg"}, {"thickness", 0.21}, {"er", 4.4}, {"material", "7628"}},
            {{"id", "In1.Cu"}, {"type", "copper"}, {"thickness", 0.015}},
            {{"id", "core1"}, {"type", "core"}, {"thickness", 1.0}, {"er", 4.6}, {"material", "FR4"}},
            {{"id", "In2.Cu"}, {"type", "copper"}, {"thickness", 0.015}},
            {{"id", "pp2"}, {"type", "prepreg"}, {"thickness", 0.21}, {"er", 4.4}, {"material", "7628"}},
            {{"id", "B.Cu"}, {"type", "copper"}, {"thickness", 0.035}}}}};
    board["nets"].push_back({{"name", "UNUSED_SIGNAL"}, {"class", "default"}});
    ki::assign_uuids(board);
    const std::string text = ki::write_kicad_pcb(board);
    const json reimported = ki::import_kicad_pcb(text);
    CHECK(reimported["stackup"]["copper_layers"] == 4);
    REQUIRE(reimported["stackup"]["layers"].size() == 7);
    CHECK(reimported["stackup"]["layers"][1]["type"] == "prepreg");
    CHECK(reimported["stackup"]["layers"][1]["thickness"] == 0.21);
    CHECK(reimported["stackup"]["layers"][1]["er"] == 4.4);
    CHECK(reimported["stackup"]["layers"][1]["material"] == "7628");
    CHECK(reimported["stackup"]["layers"][2]["id"] == "In1.Cu");
    bool found = false;
    for (const auto& net : reimported["nets"]) if (net.value("name", "") == "UNUSED_SIGNAL") found = true;
    CHECK(found);
}

TEST_CASE("copying a footprint does not reuse its pad UUID") {
    const json pad = {{"id", "p1"}, {"number", "1"}, {"pos", {0, 0}}, {"size", {1, 1}},
                      {"shape", "rect"}, {"type", "smd"}, {"layers", {"F.Cu"}},
                      {"drill", nullptr}, {"net", nullptr},
                      {"uuid", "ca75e197-6eba-42db-99e8-f961a9117b83"}};
    const json ops = json::array({
        {{"op", "pcb_add_footprint"}, {"fpid", "Test:Pad"}, {"ref", "U1"}, {"pos", {1, 1}}, {"pads", {pad}}},
        {{"op", "pcb_add_footprint"}, {"fpid", "Test:Pad"}, {"ref", "U2"}, {"pos", {3, 1}}, {"pads", {pad}}}});
    json board = chudware::ecad::apply_ops(schema::new_board("Copy"), ops)["doc"];
    CHECK_FALSE(board["footprints"][0]["pads"][0].contains("uuid"));
    CHECK_FALSE(board["footprints"][1]["pads"][0].contains("uuid"));
    ki::assign_uuids(board);
    CHECK(board["footprints"][0]["pads"][0]["uuid"] != board["footprints"][1]["pads"][0]["uuid"]);
}

TEST_CASE("multiline KiCad embedded data remains an opaque literal") {
    const std::string source = R"((kicad_pcb (version 20260206) (generator "pcbnew")
      (general (thickness 1.6)) (layers (0 "F.Cu" signal) (2 "B.Cu" signal))
      (setup (pad_to_mask_clearance 0)) (net 0 "")
      (embedded_files (file (name "model.step") (type model)
        (data |YWJj
            ZGVm|) (checksum "1234")))))";
    json doc = ki::import_kicad_pcb(source);
    ki::assign_uuids(doc);
    const auto text = ki::write_kicad_pcb(doc);
    CHECK(text.find("|YWJj\n            ZGVm|") != std::string::npos);
    json again = ki::import_kicad_pcb(text);
    ki::assign_uuids(again);
    CHECK(ki::write_kicad_pcb(again) == text);
}

TEST_CASE("multi-segment wires get independent persistent KiCad UUIDs") {
    json sch = schema::new_schematic("Wire");
    sch["wires"].push_back({{"id", "w1"}, {"sheet", "sh1"},
                            {"pts", {{0, 0}, {10, 0}, {10, 10}}}, {"bus", false}});
    ki::assign_uuids(sch);
    const std::string text = ki::write_kicad_sch(sch);
    json again = ki::import_kicad_sch(text);
    REQUIRE(again["wires"].size() == 2);
    CHECK(again["wires"][0]["uuid"] != again["wires"][1]["uuid"]);
    ki::assign_uuids(again);
    CHECK(ki::write_kicad_sch(again) == text);
}

TEST_CASE("a footprint's text fields are KiCad properties, read back as fields") {
    // #383: KiCad's parity check reported "Missing symbol field 'LCSC' in footprint" for
    // every part, because footprint fields were saved only inside Chudware.Fields.
    json board = schema::new_board("Fields");
    board["footprints"].push_back({
        {"id", "fp1"}, {"fpid", "Test:NoPads"}, {"ref", "U1"}, {"value", "MCU"},
        {"pos", {5, -5}}, {"angle", 0}, {"side", "top"}, {"pads", json::array()},
        {"graphics", json::array()}, {"fields", {{"LCSC", "C2040"}, {"height", 1.6}}}});
    ki::assign_uuids(board);
    const std::string text = ki::write_kicad_pcb(board);
    CHECK(text.find("(property \"LCSC\" \"C2040\"") != std::string::npos);
    json reopened = ki::import_kicad_pcb(text);
    REQUIRE(reopened["footprints"].size() == 1);
    CHECK(reopened["footprints"][0]["fields"]["LCSC"] == "C2040");
    CHECK(reopened["footprints"][0]["fields"]["height"] == 1.6);
    CHECK_FALSE(reopened["footprints"][0]["fields"].contains("Reference"));

    // A field taken away is taken out of the file; one changed is changed.
    reopened["footprints"][0]["fields"] = {{"MPN", "RP2040"}};
    const std::string again = ki::write_kicad_pcb(reopened);
    CHECK(again.find("\"LCSC\"") == std::string::npos);
    CHECK(again.find("Chudware.Fields") == std::string::npos);
    CHECK(ki::import_kicad_pcb(again)["footprints"][0]["fields"] == json{{"MPN", "RP2040"}});
}

TEST_CASE("a board an older Chudware saved gets its text fields as KiCad properties") {
    // #422: an older writer kept LCSC inside Chudware.Fields. Reading it back gives a plain
    // field, so nothing looked changed and the save never wrote (property "LCSC" ...).
    const std::string source = R"((kicad_pcb (version 20260206) (generator "pcbnew")
      (general (thickness 1.6)) (layers (0 "F.Cu" signal) (2 "B.Cu" signal))
      (setup (pad_to_mask_clearance 0))
      (footprint "Test:NoPads" (layer "F.Cu") (at 1 1)
        (property "Reference" "J1") (property "Value" "MOTOR 1")
        (property "Chudware.Fields" "{\"LCSC\":\"C495631\",\"height\":1.6}")))
      )";
    json board = ki::import_kicad_pcb(source);
    REQUIRE(board["footprints"].size() == 1);
    CHECK(board["footprints"][0]["fields"]["LCSC"] == "C495631");
    ki::assign_uuids(board);
    const std::string saved = ki::write_kicad_pcb(board);
    CHECK(saved.find("(property \"LCSC\" \"C495631\"") != std::string::npos);
    // The typed value stays in Chudware.Fields; the text one leaves it.
    const auto at = saved.find("Chudware.Fields");
    REQUIRE(at != std::string::npos);
    CHECK(saved.substr(at, saved.find('\n', at) - at).find("LCSC") == std::string::npos);
    CHECK(ki::import_kicad_pcb(saved)["footprints"][0]["fields"] ==
          json{{"LCSC", "C495631"}, {"height", 1.6}});
}

TEST_CASE("KiCad 10 named board nets remain editable and connected") {
    const std::string source = R"((kicad_pcb (version 20260206) (generator "pcbnew")
      (general (thickness 1.6)) (layers (0 "F.Cu" signal) (2 "B.Cu" signal))
      (setup (pad_to_mask_clearance 0))
      (footprint "Test:Pad" (layer "F.Cu") (at 1 1)
        (property "Reference" "U1") (property "Value" "Test")
        (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu" "F.Paste" "F.Mask") (net "GND")))
      (segment (start 1 1) (end 2 1) (width 0.25) (layer "F.Cu") (net "GND"))
      (via (at 2 1) (size 0.8) (drill 0.4) (layers "F.Cu" "B.Cu") (net "GND"))
      (zone (net "GND") (net_name "GND") (layer "F.Cu")
        (connect_pads (clearance 0.3)) (min_thickness 0.25)
        (polygon (pts (xy 0 0) (xy 4 0) (xy 4 4) (xy 0 4))))))";
    json board = ki::import_kicad_pcb(source);
    REQUIRE(board["footprints"].size() == 1);
    REQUIRE(board["tracks"].size() == 1);
    REQUIRE(board["vias"].size() == 1);
    REQUIRE(board["zones"].size() == 1);
    CHECK(board["footprints"][0]["pads"][0]["net"] == "GND");
    CHECK(board["tracks"][0]["net"] == "GND");
    CHECK(board["vias"][0]["net"] == "GND");
    CHECK(board["zones"][0]["net"] == "GND");
    board["nets"].push_back({{"name", "VCC"}, {"class", "default"}});
    board["footprints"][0]["pads"][0]["net"] = "VCC";
    board["tracks"][0]["net"] = "VCC";
    board["vias"][0]["net"] = "VCC";
    board["zones"][0]["net"] = "VCC";
    ki::assign_uuids(board);
    const json reopened = ki::import_kicad_pcb(ki::write_kicad_pcb(board));
    CHECK(reopened["footprints"][0]["pads"][0]["net"] == "VCC");
    CHECK(reopened["tracks"][0]["net"] == "VCC");
    CHECK(reopened["vias"][0]["net"] == "VCC");
    CHECK(reopened["zones"][0]["net"] == "VCC");
}

TEST_CASE("KiCad keywords stay bare when a board or pour is written") {
    // KiCad 10 refuses the whole file over a quoted connect_pads mode, and drops a quoted pad property.
    const std::string text = R"((kicad_pcb (version 20260206) (generator "pcbnew") (general (thickness 1.6)) (paper "A4")
      (layers (0 "F.Cu" signal) (2 "B.Cu" signal) (25 "Edge.Cuts" user)) (setup) (net 0 "") (net 1 "GND")
      (footprint "T:P" (layer "F.Cu") (uuid "11111111-1111-1111-1111-111111111111") (at 5 5)
        (property "Reference" "U1" (at 0 0 0) (layer "F.SilkS"))
        (pad "1" smd rect (at 0 0) (size 1 1) (property pad_prop_heatsink) (layers "F.Cu") (net 1 "GND")
          (uuid "22222222-2222-2222-2222-222222222222")))
      (zone (net 1) (net_name "GND") (layer "F.Cu") (uuid "33333333-3333-3333-3333-333333333333") (hatch edge 0.5)
        (connect_pads thru_hole_only (clearance 0.3)) (min_thickness 0.25) (fill yes (thermal_gap 0.3) (thermal_bridge_width 0.3))
        (polygon (pts (xy 0 0) (xy 9 0) (xy 9 9) (xy 0 9))))))";
    json board = ki::import_kicad_pcb(text);
    CHECK(ki::write_kicad_pcb(board).find("(property pad_prop_heatsink)") != std::string::npos);
    REQUIRE(board["zones"].size() == 1);
    board["zones"][0]["clearance"] = 0.4;
    const std::string edited = ki::write_kicad_pcb(board);
    CHECK(edited.find("(connect_pads thru_hole_only") != std::string::npos);
    CHECK(edited.find("(clearance 0.4)") != std::string::npos);
}

TEST_CASE("a board with a length-tuned track stays readable for KiCad after an edit") {
    // KiCad 10 refuses the whole file over an unquoted side.
    json board = ki::import_kicad_pcb(R"((kicad_pcb (version 20260206) (generator "pcbnew")
      (layers (0 "F.Cu" signal) (2 "B.Cu" signal))
      (generated (uuid "11111111-1111-1111-1111-111111111111") (type tuning_pattern) (name "Tuning Pattern")
        (layer "B.Cu") (initial_side "right") (tuning_mode "single") (rounded yes) (members))))");
    board["tracks"].push_back({{"id", "t1"}, {"net", nullptr}, {"layer", "F.Cu"}, {"p1", {0, 0}}, {"p2", {5, 0}}, {"width", 0.2}});
    ki::assign_uuids(board);
    const std::string written = ki::write_kicad_pcb(board);
    CHECK(written.find("(initial_side \"right\")") != std::string::npos);
    CHECK(written.find("(type tuning_pattern)") != std::string::npos);
    CHECK(written.find("(rounded yes)") != std::string::npos);
}

TEST_CASE("KiCad's other bare words stay bare") {
    json board = ki::import_kicad_pcb(R"((kicad_pcb (version 20260206)
      (generator "pcbnew") (paper "A4" portrait) (layers (0 "F.Cu" signal) (2 "B.Cu" signal) (25 "Edge.Cuts" user))
      (footprint "T:P" (layer "F.Cu") (at 5 5) (fp_text user "hide" (at 0 0) (layer "F.Cu") hide))
      (target plus (at 1 1) (size 5) (width 0.15) (layer "Edge.Cuts"))))");
    ki::assign_uuids(board);
    const std::string written = ki::write_kicad_pcb(board);
    CHECK(written.find("(paper \"A4\" portrait)") != std::string::npos);
    CHECK(written.find("(target plus") != std::string::npos);
    CHECK(written.find("(fp_text user \"hide\"") != std::string::npos);
    CHECK(written.find(" hide") != std::string::npos);
}

TEST_CASE("a pad may name inner layers its board does not have") {
    // KiCad's own two-layer templates and some library parts do; KiCad ignores those layers.
    json board = ki::import_kicad_pcb(R"((kicad_pcb (version 20260206) (generator "pcbnew")
      (layers (0 "F.Cu" signal) (2 "B.Cu" signal)) (footprint "T:H" (layer "F.Cu") (at 5 5)
      (pad "1" thru_hole circle (at 0 0) (size 1.6 1.6) (drill 1) (layers "*.Cu" "*.Mask" "In1.Cu" "In30.Cu")))))");
    CHECK(schema::validate(board).empty());
    CHECK(schema::pad_copper_layers(board["footprints"][0]["pads"][0], 2) == std::set<std::string>{"F.Cu", "B.Cu"});
    board["footprints"][0]["pads"][0]["layers"].push_back("In31.Cu");
    CHECK_FALSE(schema::validate(board).empty());
}

TEST_CASE("a slotted hole keeps both sizes from a library footprint to a new board") {
    const json library = ki::import_kicad_pcb(R"((kicad_pcb (version 20260206) (generator "pcbnew")
      (layers (0 "F.Cu" signal) (2 "B.Cu" signal)) (footprint "T:T" (layer "F.Cu") (at 5 5)
      (pad "SH" thru_hole oval (at -4.32 -3.13) (size 1 2.1) (drill oval 0.6 1.7) (layers "*.Cu" "*.Mask")))))");
    json fp = library["footprints"][0];
    REQUIRE(fp["pads"].size() == 1);
    fp["pads"][0].erase("uuid");
    fp["pads"][0].erase("kicad_extra");
    CHECK(fp["pads"][0]["drill"]["width"] == 1.7);
    json board = schema::new_board("Slot");
    board = chudware::ecad::apply_ops(board, json::array({{{"op", "pcb_add_footprint"}, {"fpid", "T:T"},
        {"ref", "J1"}, {"pos", {5, 5}}, {"pads", fp["pads"]}}}))["doc"];
    ki::assign_uuids(board);
    CHECK(ki::write_kicad_pcb(board).find("(drill oval 0.6 1.7") != std::string::npos);
}

namespace {
// One GND zone on `layers` with copper on each, and a rule area.
std::string layered_board(const std::string& layers) {
    std::string fills;
    for (const char* layer : {"F.Cu", "In1.Cu", "In2.Cu", "B.Cu", "User.1"})
        fills += "(filled_polygon (layer \"" + std::string(layer) +
                 "\") (pts (xy 1 1) (xy 9 1) (xy 9 9)))";
    return R"((kicad_pcb (version 20260206) (generator "pcbnew") (general (thickness 1.6))
      (layers (0 "F.Cu" signal) (4 "In1.Cu" signal) (6 "In2.Cu" signal) (2 "B.Cu" signal))
      (zone (net "GND") (layers )" + layers + R"() (uuid "aaaaaaaa-0000-4000-8000-000000000001") (hatch edge 0.5)
        (connect_pads (clearance 0.3)) (min_thickness 0.25) (fill yes (thermal_gap 0.3) (thermal_bridge_width 0.3))
        (polygon (pts (xy 0 0) (xy 10 0) (xy 10 10) (xy 0 10))) )" + fills + R"()
      (zone (net "") (layers "F.Cu" "B.Cu") (uuid "aaaaaaaa-0000-4000-8000-000000000002")
        (keepout (tracks allowed) (vias not_allowed) (pads allowed) (copperpour not_allowed) (footprints allowed))
        (polygon (pts (xy 2 2) (xy 3 2) (xy 3 3)))))
)";
}
std::size_t count(const std::string& text, const std::string& part) {
    std::size_t n = 0;
    for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) ++n;
    return n;
}
json zone_layer_list(const json& board) {
    json out = json::array();
    for (const auto& zone : board["zones"]) out.push_back(zone["layer"]);
    return out;
}
}  // namespace

TEST_CASE("a KiCad zone on several layers is read on all of them and saved as one") {
    for (const auto& [layers, read] : std::vector<std::pair<std::string, json>>{
             {R"("F.Cu" "B.Cu" "User.1")", {"F.Cu", "B.Cu"}},
             {R"("F&B.Cu" "User.1")", {"F.Cu", "B.Cu"}},
             {R"("*.Cu" "User.1")", {"F.Cu", "In1.Cu", "In2.Cu", "B.Cu"}},
             {R"("In1.Cu" "In2.Cu" "User.1")", {"In1.Cu", "In2.Cu"}}}) {
        CAPTURE(layers);
        json board = ki::import_kicad_pcb(layered_board(layers));
        CHECK(zone_layer_list(board) == read);
        for (auto& zone : board["zones"]) {
            CHECK(zone["filled_polys"].size() == 1);
            zone["filled_polys"] = json::array({{{1, -2}, {8, -2}, {8, -8}}});
        }
        ki::assign_uuids(board);
        const std::string saved = ki::write_kicad_pcb(board);
        CHECK(count(saved, "(zone") == 2);
        CHECK(count(saved, "(keepout") == 1);
        CHECK(saved.find(layers.substr(0, layers.size() - 1)) != std::string::npos);
        CHECK(count(saved, "(filled_polygon") == 5);  // also the copper on layers we did not read
        const json again = ki::import_kicad_pcb(saved);
        CHECK(zone_layer_list(again) == read);
        for (const auto& zone : again["zones"]) CHECK(zone["filled_polys"] == board["zones"][0]["filled_polys"]);
    }
}

TEST_CASE("a KiCad rule area is read as a keepout and kept through a save") {
    json board = ki::import_kicad_pcb(layered_board(R"("F.Cu")"));
    const auto check = [](const json& doc) {
        const auto areas = chudware::ecad::keepout_areas(doc);
        REQUIRE(areas.size() == 1);
        CHECK(areas[0].uuid == "aaaaaaaa-0000-4000-8000-000000000002");
        CHECK(areas[0].layers == std::set<std::string>{"F.Cu", "B.Cu"});
        CHECK(areas[0].vias);
        CHECK(areas[0].pour);
        CHECK_FALSE(areas[0].tracks);
        CHECK_FALSE(areas[0].pads);
        CHECK_FALSE(areas[0].footprints);
        // In the document's +y-up frame.
        CHECK(areas[0].polygon == std::vector<std::pair<double, double>>{{2, -2}, {3, -2}, {3, -3}});
    };
    check(board);
    ki::assign_uuids(board);
    check(ki::import_kicad_pcb(ki::write_kicad_pcb(board)));
}

TEST_CASE("editing one layer of a KiCad zone leaves the copper of the others") {
    json board = ki::import_kicad_pcb(layered_board(R"("*.Cu" "User.1")"));
    board["nets"].push_back({{"name", "VCC"}, {"class", "default"}});
    json op;
    json layers{"F.Cu", "In1.Cu", "In2.Cu", "B.Cu"};
    int zones = 2;
    SUBCASE("another net") {
        op = {{"op", "pcb_edit_zone"}, {"id", "z2"}, {"net", "VCC"}};
        layers = {"F.Cu", "In2.Cu", "B.Cu", "In1.Cu"};
        zones = 3;
    }
    SUBCASE("the first layer, which the others then no longer follow") {
        op = {{"op", "pcb_edit_zone"}, {"id", "z1"}, {"net", "VCC"}};
        zones = 3;
    }
    SUBCASE("removed") {
        op = {{"op", "pcb_delete_zone"}, {"zone", "z1"}, {"id", "z1"}};
        layers = {"In1.Cu", "In2.Cu", "B.Cu"};
    }
    board = chudware::ecad::apply_ops(board, json::array({op}))["doc"];
    ki::assign_uuids(board);
    const std::string saved = ki::write_kicad_pcb(board);
    CHECK(count(saved, "(zone") == zones);
    const json again = ki::import_kicad_pcb(saved);
    CHECK(zone_layer_list(again) == layers);
    std::set<std::string> ids;
    for (const auto& zone : again["zones"]) {
        CHECK(zone["filled_polys"].empty() == (zone["net"] == "VCC"));
        ids.insert(zone["uuid"].get<std::string>() + zone["net"].get<std::string>());
    }
    CHECK(ids.size() == static_cast<std::size_t>(zones - 1));
}

TEST_CASE("KiCad 10 buried vias stay buried") {
    json board = ki::import_kicad_pcb(R"((kicad_pcb (version 20260206) (generator "pcbnew") (general (thickness 1.6))
      (layers (0 "F.Cu" signal) (4 "In1.Cu" signal) (6 "In2.Cu" signal) (2 "B.Cu" signal))
      (via buried (at 5 5) (size 0.8) (drill 0.4) (layers "In1.Cu" "In2.Cu") (net "GND") (uuid "bbbbbbbb-0000-4000-8000-000000000001"))))");
    REQUIRE(board["vias"].size() == 1);
    CHECK(board["vias"][0]["type"] == "buried");
    board["vias"][0]["type"] = "through";
    const std::string through = ki::write_kicad_pcb(board);
    CHECK(through.find("(via buried") == std::string::npos);
    json again = ki::import_kicad_pcb(through);
    again["vias"][0]["type"] = "buried";
    CHECK(ki::import_kicad_pcb(ki::write_kicad_pcb(again))["vias"][0]["type"] == "buried");
}

TEST_CASE("a buried via joins only the layers it reaches") {
    const std::string head = R"((kicad_pcb (version 20260206) (generator "pcbnew") (general (thickness 1.6))
      (layers (0 "F.Cu" signal) (4 "In1.Cu" signal) (6 "In2.Cu" signal) (2 "B.Cu" signal)) (via )";
    const std::string tail = R"( (at 10 10) (size 0.8) (drill 0.4) (layers "In1.Cu" "In2.Cu") (net "GND"))
      (segment (start 5 10) (end 10 10) (width 0.25) (layer "F.Cu") (net "GND"))
      (segment (start 10 10) (end 15 10) (width 0.25) (layer "B.Cu") (net "GND"))
      (segment (start 5 10.5) (end 15 10.5) (width 0.25) (layer "F.Cu") (net "VCC"))
      (footprint "T:A" (layer "F.Cu") (at 5 10) (property "Reference" "A1")
        (pad "1" smd circle (at 0 0) (size 0.4 0.4) (layers "F.Cu") (net "GND")))
      (footprint "T:B" (layer "F.Cu") (at 15 10) (property "Reference" "B1")
        (pad "1" smd circle (at 0 0) (size 0.4 0.4) (layers "B.Cu") (net "GND")))))";
    const auto via_near_track = [](const json& board) {
        for (const auto& item : chudware::ecad::run_drc(board))
            if (item.dump().find("v1") != std::string::npos && item["rule"] == "clearance") return true;
        return false;
    };
    const json through = ki::import_kicad_pcb(head + tail);
    CHECK(chudware::ecad::ratsnest(through).empty());
    CHECK(via_near_track(through));
    const json buried = ki::import_kicad_pcb(head + "buried" + tail);
    CHECK(chudware::ecad::ratsnest(buried).size() == 2);
    CHECK_FALSE(via_near_track(buried));
}

namespace {
// Two pads of one part as KiCad stores them: positions relative to the part but flipped for the
// back, angles absolute. In the library pad 1 is at (-1.5, 2) unturned, pad 2 at (1, -0.5) at 90.
std::string kicad_part(double angle, bool back, double text_angle, double pad1, double pad2,
                       const std::string& order = "layer at") {
    const auto num = [](double v) { std::ostringstream s; s << v; return s.str(); };
    const std::string y = back ? "-" : "", y2 = back ? "" : "-", side = back ? "B" : "F";
    const std::string layer = "(layer \"" + side + ".Cu\")", at = "(at 10 20 " + num(angle) + ")";
    const auto pad = [&](const char* n, const std::string& pos, double a) {
        return std::string("(pad \"") + n + "\" smd roundrect (at " + pos + " " + num(a) +
               ") (size 0.6 1.55) (layers \"" + side + ".Cu\" \"" + side + ".Mask\") (roundrect_rratio 0.25))";
    };
    return "(footprint \"T:NoSuchPart\" " + (order == "layer at" ? layer + " " + at : at + " " + layer) +
           "(property \"Reference\" \"J1\" (at 0 " + y + "3 " + num(text_angle) + ") (layer \"" + side + ".SilkS\"))" +
           "(fp_line (start -3 " + y + "1) (end 3 " + y + "1) (stroke (width 0.1) (type solid)) (layer \"" + side + ".CrtYd\"))" +
           pad("1", "-1.5 " + y2 + "2", pad1) + pad("2", "1 " + y + "0.5", pad2) + ")";
}
std::string board_text(const std::string& parts, const std::string& generator = "\"pcbnew\"",
                       const std::string& version = "10.0") {
    return "(kicad_pcb (version 20260206) (generator " + generator + ") (generator_version \"" + version +
           "\") (general (thickness 1.6)) (layers (0 \"F.Cu\" signal) (2 \"B.Cu\" signal)) (setup)" + parts + ")";
}
double turn(double degrees) {
    const double a = std::fmod(std::fmod(degrees, 360.0) + 360.0, 360.0);
    return a;
}
// The (at ...) of pad `number` in the first footprint of a written board.
json pad_place(const std::string& text, const std::string& number) {
    for (const json& node : ki::sexpr_parse(text)) {
        if (!node.is_array() || node[0] != "footprint") continue;
        for (const json& part : node) {
            if (!part.is_array() || part[0] != "pad" || part[1] != number) continue;
            for (const json& field : part)
                if (field.is_array() && field[0] == "at")
                    return json::array({field[1], field[2], field.size() > 3 ? field[3] : json(0)});
        }
    }
    return json();
}
void check_library_frame(const json& fp) {
    REQUIRE(fp["pads"].size() == 2);
    CHECK(fp["pads"][0]["pos"] == json::array({-1.5, 2.0}));
    CHECK(fp["pads"][1]["pos"] == json::array({1.0, -0.5}));
    CHECK(fp["pads"][0]["angle"].get<double>() == doctest::Approx(0.0));
    CHECK(fp["pads"][1]["angle"].get<double>() == doctest::Approx(90.0));
    CHECK(fp["graphics"][0]["p1"] == json::array({-3.0, -1.0}));
}
}  // namespace

TEST_CASE("a KiCad pad angle is footprint-local in the document and exact again in the file") {
    for (const bool back : {false, true})
        for (const double angle : {0.0, 90.0, 180.0, 270.0, 45.0}) {
            CAPTURE(back);
            CAPTURE(angle);
            const double pad1 = turn(angle), pad2 = turn(angle + (back ? -90 : 90));
            const std::string text = board_text(kicad_part(angle, back, 0, pad1, pad2));
            json doc = ki::import_kicad_pcb(text);
            json& fp = doc["footprints"][0];
            check_library_frame(fp);
            CHECK(schema::pad_world_angle(fp, fp["pads"][1]) ==
                  doctest::Approx(angle + (back ? -90 : 90)));
            // KiCad: part origin + the stored offset turned by the part's angle (y down).
            const double r = angle * std::acos(-1.0) / 180.0, px = -1.5, py = back ? -2.0 : 2.0;
            const auto [x, y] = schema::pad_world(fp, fp["pads"][0]);
            CHECK(x == doctest::Approx(10 + px * std::cos(r) - py * std::sin(r)));
            CHECK(y == doctest::Approx(-20 + px * std::sin(r) + py * std::cos(r)));

            ki::assign_uuids(doc);
            const std::string saved = ki::write_kicad_pcb(doc);
            CHECK(pad_place(saved, "1") == pad_place(text, "1"));
            CHECK(pad_place(saved, "2") == pad_place(text, "2"));

            // Turned in Chudware, its pads and its text turn with it in the file.
            fp["angle"] = angle + 90;
            const std::string turned = ki::write_kicad_pcb(doc);
            CHECK(pad_place(turned, "1")[2].get<double>() == doctest::Approx(turn(pad1 + 90)));
            CHECK(pad_place(turned, "2")[2].get<double>() == doctest::Approx(turn(pad2 + 90)));
            check_library_frame(ki::import_kicad_pcb(turned)["footprints"][0]);

            // Moved to the other side and back, it is the same part.
            fp["angle"] = angle;
            json flipped = chudware::ecad::apply_ops(doc, json::array({{{"op", "pcb_edit_footprint"},
                {"id", "fp1"}, {"side", back ? "top" : "bottom"}}}))["doc"];
            CHECK(flipped["footprints"][0]["pads"][0]["layers"][0] == (back ? "F.Cu" : "B.Cu"));
            const std::string other = ki::write_kicad_pcb(flipped);
            CHECK(pad_place(other, "1")[1] == -pad_place(text, "1")[1].get<double>());
            CHECK(other.find(back ? "B.CrtYd" : "F.CrtYd") == std::string::npos);
            const json again = ki::import_kicad_pcb(other);
            check_library_frame(again["footprints"][0]);
            json returned = again;
            returned["footprints"][0]["side"] = back ? "bottom" : "top";
            for (auto& pad : returned["footprints"][0]["pads"]) pad["layers"] = fp["pads"][0]["layers"];
            CHECK(pad_place(ki::write_kicad_pcb(returned), "2") == pad_place(text, "2"));
        }
}

TEST_CASE("checks see a turned KiCad part as they see the same part unturned") {
    // Four 0.6 mm pads at 1 mm pitch: 0.4 mm apart. Turned twice they would overlap.
    for (const bool back : {false, true})
        for (const double angle : {0.0, 90.0, 180.0, 270.0}) {
            CAPTURE(back);
            CAPTURE(angle);
            std::ostringstream part;
            const char side = back ? 'B' : 'F';
            part << "(footprint \"T:P\" (layer \"" << side << ".Cu\") (at 10 20 " << angle << ")";
            for (int i = 0; i < 4; ++i)
                part << "(pad \"" << i + 1 << "\" smd rect (at " << i - 1.5 << " 2 " << angle
                     << ") (size 0.6 1.55) (layers \"" << side << ".Cu\" \"" << side << ".Mask\"))";
            part << ")";
            json doc = ki::import_kicad_pcb(board_text(part.str()));
            for (const json& v : chudware::ecad::run_dfm(doc)) CHECK(v["rule"] != "mask_sliver");
            for (int i = 0; i < 4; ++i) {
                const std::string net = "N" + std::to_string(i);
                doc["nets"].push_back({{"name", net}, {"class", "default"}});
                doc["footprints"][0]["pads"][i]["net"] = net;
            }
            for (const json& v : chudware::ecad::run_drc(doc)) CHECK(v["rule"] != "clearance");
        }
}

TEST_CASE("a part placed in Chudware has absolute pad angles and KiCad's back side in the file") {
    const json pads = json::array({
        {{"id", "p1"}, {"number", "1"}, {"pos", {-1.5, 2}}, {"angle", 0}, {"shape", "rect"}, {"size", {0.6, 1.55}},
         {"type", "smd"}, {"layers", {"F.Cu", "F.Mask"}}, {"drill", nullptr}},
        {{"id", "p2"}, {"number", "2"}, {"pos", {1, -0.5}}, {"angle", 90}, {"shape", "rect"}, {"size", {0.6, 1.55}},
         {"type", "smd"}, {"layers", {"F.Cu", "F.Mask"}}, {"drill", nullptr}}});
    const json def{{"pads", pads}, {"graphics", json::array({{{"type", "line"}, {"p1", {-3, -1}}, {"p2", {3, -1}},
                                                             {"layer", "F.CrtYd"}}})}};
    for (const bool back : {false, true}) {
        CAPTURE(back);
        json board = chudware::ecad::apply_ops(schema::new_board("Native"), json::array({{{"op", "pcb_add_footprint"},
            {"fpid", "T:NoSuchPart"}, {"ref", "J1"}, {"pos", {10, -20}}, {"angle", 45},
            {"side", back ? "bottom" : "top"}, {"def", def}}}))["doc"];
        CHECK(board["footprints"][0]["pads"][0]["layers"][0] == (back ? "B.Cu" : "F.Cu"));
        CHECK(board["footprints"][0]["graphics"][0]["layer"] == (back ? "B.CrtYd" : "F.CrtYd"));
        ki::assign_uuids(board);
        const std::string text = ki::write_kicad_pcb(board);
        CHECK(pad_place(text, "1") == json::array({-1.5, back ? 2.0 : -2.0, 45.0}));
        CHECK(pad_place(text, "2") == json::array({1.0, back ? -0.5 : 0.5, back ? 315.0 : 135.0}));
        const json again = ki::import_kicad_pcb(text);
        check_library_frame(again["footprints"][0]);
        CHECK(schema::pad_world(again["footprints"][0], again["footprints"][0]["pads"][0]) ==
              schema::pad_world(board["footprints"][0], board["footprints"][0]["pads"][0]));
    }
}

TEST_CASE("boards saved by an older Chudware open with correct pads") {
    const auto open = [](const std::string& part, const std::string& version, ki::BoardUpgrade& upgrade) {
        return ki::import_kicad_pcb(board_text(part, "\"chudware\"", version), &upgrade);
    };
    ki::BoardUpgrade upgrade;
    SUBCASE("a KiCad part keeps its absolute angles") {
        check_library_frame(open(kicad_part(90, false, 90, 90, 180), "10.0", upgrade)["footprints"][0]);
        CHECK_FALSE(upgrade.changed);
        CHECK(upgrade.warnings.empty());
        check_library_frame(open(kicad_part(90, true, 270, 90, 0), "10.0", upgrade)["footprints"][0]);
        CHECK_FALSE(upgrade.changed);
    }
    SUBCASE("a KiCad part the older version turned without its pads") {
        // It wrote the placement it changed as a decimal, which KiCad never does for 90.
        std::string part = kicad_part(90, false, 0, 0, 90);
        part.replace(part.find("(at 10 20 90)"), 13, "(at 10 20 90.0)");
        check_library_frame(open(part, "10.0", upgrade)["footprints"][0]);
        CHECK(upgrade.changed);
        REQUIRE(upgrade.warnings.size() == 1);  // the part is in no library to compare with
        CHECK(upgrade.warnings[0].find("J1") != std::string::npos);
    }
    SUBCASE("a KiCad part the older version did not turn keeps its pads, whatever its texts say") {
        // The reference turned on its own in KiCad, beside a pad that is turned in the library.
        check_library_frame(open(kicad_part(0, false, 90, 0, 90), "10.0", upgrade)["footprints"][0]);
        CHECK_FALSE(upgrade.changed);
        CHECK(upgrade.warnings.empty());
    }
    SUBCASE("a part the older version placed, with local angles") {
        const json front = open(kicad_part(90, false, 0, 0, 90, "at layer"), "10.0", upgrade)["footprints"][0];
        check_library_frame(front);
        CHECK(upgrade.changed);
        CHECK(upgrade.warnings.empty());
        // On the back it wrote unflipped positions but showed and routed them mirrored.
        std::string part = kicad_part(30, false, 0, 0, 90, "at layer");
        part.replace(part.find("(layer \"F.Cu\")"), 14, "(layer \"B.Cu\")");
        const json back = open(part, "10.0", upgrade)["footprints"][0];
        check_library_frame(back);
        const double r = 30 * std::acos(-1.0) / 180.0, px = 1.5, py = 2.0;
        const auto [x, y] = schema::pad_world(back, back["pads"][0]);
        CHECK(x == doctest::Approx(10 + px * std::cos(r) - py * std::sin(r)));
        CHECK(y == doctest::Approx(-20 + px * std::sin(r) + py * std::cos(r)));
        CHECK(upgrade.warnings.size() == 1);  // its pads were left on the front copper
    }
    SUBCASE("a KiCad part the older version moved to the back, leaving all else on the front") {
        std::string part = kicad_part(30, false, 30, 30, 120);
        part.replace(part.find("(layer \"F.Cu\")"), 14, "(layer \"B.Cu\")");
        json doc = open(part, "10.0", upgrade);
        const json& fp = doc["footprints"][0];
        check_library_frame(fp);
        CHECK(upgrade.changed);
        CHECK(fp["angle"] == 210.0);  // where it was shown
        CHECK(fp["graphics"][0]["layer"] == "B.CrtYd");
        CHECK(fp["pads"][0]["layers"][0] == "F.Cu");  // tracks may end there; the warning says so
        REQUIRE(upgrade.warnings.size() == 1);
        doc = chudware::ecad::apply_ops(doc, json::array({{{"op", "pcb_edit_footprint"},
            {"id", "fp1"}, {"side", "bottom"}}}))["doc"];
        CHECK(doc["footprints"][0]["pads"][0]["layers"][0] == "B.Cu");
        CHECK(doc["footprints"][0]["graphics"][0]["layer"] == "B.CrtYd");
        ki::assign_uuids(doc);
        const std::string text = ki::write_kicad_pcb(doc);
        CHECK(text.find("\"F.Mask\"", text.find("(footprint")) == std::string::npos);
        check_library_frame(ki::import_kicad_pcb(text)["footprints"][0]);
    }
    SUBCASE("a through-hole part the older version moved to the back") {
        // Its pads are on both sides' copper; only its texts and graphics show where it came from.
        std::string part = kicad_part(30, false, 30, 30, 120);
        part.replace(part.find("(layer \"F.Cu\")"), 14, "(layer \"B.Cu\")");
        const std::string smd = "\"F.Cu\" \"F.Mask\"";
        for (std::size_t at; (at = part.find(smd)) != std::string::npos;)
            part.replace(at, smd.size(), "\"*.Cu\" \"*.Mask\"");
        json doc = open(part, "10.0", upgrade);
        const json& fp = doc["footprints"][0];
        check_library_frame(fp);
        CHECK(upgrade.changed);
        CHECK(fp["angle"] == 210.0);  // where it was shown
        CHECK(fp["graphics"][0]["layer"] == "B.CrtYd");
        CHECK(fp["pads"][0]["layers"][0] == "*.Cu");
        CHECK(upgrade.warnings.empty());  // nothing is left for the user to set right
    }
    SUBCASE("boards by this version are taken as they are") {
        const json doc = open(kicad_part(90, false, 0, 0, 90), "10.1", upgrade);
        CHECK_FALSE(upgrade.changed);
        CHECK(doc["footprints"][0]["pads"][0]["angle"] == 270.0);
    }
    SUBCASE("saving writes the corrected pads, and only the first opening corrects them") {
        OracleFixture fixture;
        const fs::path file = fixture.dir / "old.kicad_pcb";
        { std::ofstream out(file); out << board_text(kicad_part(90, false, 0, 0, 90, "at layer"), "\"chudware\""); }
        const json opened = chudware::ecad::ecad_open(file.u8string());
        const std::string id = opened["doc_id"];
        CHECK(opened["warnings"].size() == 1);
        CHECK(chudware::ecad::session_file_info(id, false)["dirty"] == true);
        chudware::ecad::ecad_save(id, "", nullptr);
        const std::string saved = read_file(file);
        CHECK(pad_place(saved, "1")[2] == 90);
        CHECK(pad_place(saved, "2")[2] == 180);
        const json again = chudware::ecad::ecad_open(file.u8string());
        check_library_frame(again["tree"]["footprints"][0]);
        CHECK(again["warnings"].empty());
        CHECK(chudware::ecad::session_file_info(again["doc_id"], false)["dirty"] == false);
    }
    SUBCASE("a pre-KiCad document with an imported part") {
        OracleFixture fixture;
        const fs::path file = fixture.dir / "old.json";
        json doc = schema::new_board("Old");
        doc["footprints"] = ki::import_kicad_pcb(board_text(kicad_part(90, true, 270, 90, 0)))["footprints"];
        json& fp = doc["footprints"][0];
        for (json* holder : {&fp, &fp["pads"][0], &fp["pads"][1], &fp["graphics"][0]})
            for (const char* key : {"kicad_tag", "kicad_extra", "kicad_original"}) holder->erase(key);
        // As that importer stored it: the file's values with only y turned up.
        fp["pads"][0]["pos"] = {-1.5, -2.0}; fp["pads"][0]["angle"] = 90;
        fp["pads"][1]["pos"] = {1.0, 0.5};   fp["pads"][1]["angle"] = 0;
        fp["graphics"][0]["p1"] = {-3.0, 1.0}; fp["graphics"][0]["p2"] = {3.0, 1.0};
        { std::ofstream out(file); out << doc.dump(); }
        check_library_frame(chudware::ecad::ecad_open(file.u8string())["tree"]["footprints"][0]);
    }
}

TEST_CASE("KiCad's signal-typed User layers are not copper layers") {
    // #376: KiCad types User.1..User.9 "signal"; counting them made a 2-layer board 12 layers.
    const std::string text =
        "(kicad_pcb (version 20241229) (generator \"pcbnew\") (general (thickness 1.6))\n"
        " (layers (0 \"F.Cu\" signal) (2 \"B.Cu\" signal) (25 \"Edge.Cuts\" user)\n"
        "  (39 \"User.1\" signal) (41 \"User.2\" signal) (43 \"User.3\" signal))\n"
        " (net 0 \"\"))\n";
    CHECK(chudware::ecad::kicad::import_kicad_pcb(text)["stackup"]["copper_layers"] == 2);
}

// ---------------------------------------------------------------- hierarchical sheets
// testdata/fixtures/ecad/hierarchy: the root shows amp.kicad_sch twice (amp_a, amp_b) and
// sub/psu.kicad_sch, which shows filt.kicad_sch from its own folder (sub/filt.kicad_sch).
namespace {
fs::path hierarchy_fixture() { return chudware::source::path("testdata/fixtures/ecad/hierarchy"); }

struct HierarchyCopy {
    fs::path dir = fs::temp_directory_path() /
        ("chudware-kicad-hierarchy-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path root = dir / "hierarchy.kicad_sch";
    HierarchyCopy() { fs::copy(hierarchy_fixture(), dir, fs::copy_options::recursive); }
    ~HierarchyCopy() { std::error_code ec; fs::remove_all(dir, ec); }
};

const json* sheet_named(const json& doc, const std::string& name) {
    for (const auto& sheet : doc["sheets"]) if (sheet.value("name", "") == name) return &sheet;
    return nullptr;
}
std::map<std::string, std::string> refs_by_sheet(const json& doc) {
    std::map<std::string, std::string> refs;
    for (const auto& symbol : doc["symbols"]) refs[symbol.value("ref", "")] = symbol.value("sheet", "");
    return refs;
}
// Each net as its set of "REF.pin" members, the way KiCad's netlist groups them.
std::set<std::set<std::string>> connectivity(const json& doc) {
    std::set<std::set<std::string>> nets;
    const json netlist = chudware::ecad::build_netlist(doc);
    for (const auto& [name, members] : netlist["nets"].items()) {
        std::set<std::string> pins;
        for (const auto& member : members) pins.insert(member.value("ref", "") + "." + member.value("pin", ""));
        nets.insert(pins);
    }
    return nets;
}
}  // namespace

TEST_CASE("a hierarchical KiCad schematic imports every sub-sheet file onto its own sheet") {
    const json doc = ki::import_kicad_sch((hierarchy_fixture() / "hierarchy.kicad_sch").u8string());
    CHECK(doc["warnings"].empty());
    REQUIRE(doc["sheets"].size() == 5);
    const json* amp_a = sheet_named(doc, "amp_a");
    const json* amp_b = sheet_named(doc, "amp_b");
    const json* psu = sheet_named(doc, "psu");
    const json* filter = sheet_named(doc, "filter");
    REQUIRE((amp_a && amp_b && psu && filter));
    CHECK((*amp_a)["instances_of"] == "amp.kicad_sch");
    CHECK((*amp_b)["instances_of"] == "amp.kicad_sch");
    CHECK((*filter)["parent"] == (*psu)["id"]);
    CHECK((*filter)["instances_of"] == "filt.kicad_sch");
    CHECK(schema::validate(doc).empty());

    // One file used twice: a copy per instance, each with that instance's reference.
    const auto refs = refs_by_sheet(doc);
    CHECK(refs.at("R1") == "sh1");
    CHECK(refs.at("R101") == (*amp_a)["id"]);
    CHECK(refs.at("R201") == (*amp_b)["id"]);
    CHECK(refs.at("R301") == (*psu)["id"]);
    CHECK(refs.at("R401") == (*filter)["id"]);

    // KiCad's netlist of the fixture (kicad-cli sch export netlist).
    const std::set<std::set<std::string>> expected{
        {"R1.1", "R101.1"}, {"R1.2", "R201.1"}, {"R101.2", "R201.2", "R301.1"},
        {"R301.2", "R401.1"}, {"R401.2"}};
    CHECK(connectivity(doc) == expected);
}

TEST_CASE("a hierarchical KiCad schematic saves each sheet back to its own file") {
    json doc = ki::import_kicad_sch((hierarchy_fixture() / "hierarchy.kicad_sch").u8string());
    ki::assign_uuids(doc);
    const auto files = ki::write_kicad_sch_files(doc);
    std::vector<std::string> paths;
    for (const auto& file : files) paths.push_back(file.path);
    CHECK(paths == std::vector<std::string>{"", "amp.kicad_sch", "sub/psu.kicad_sch", "sub/filt.kicad_sch"});
    CHECK(files[0].text == ki::write_kicad_sch(doc));
    // The root file holds only the root sheet: its own symbol and the three sheet symbols.
    const json root_tree = ki::sexpr_parse(files[0].text);
    int symbols = 0, sheets = 0;
    for (const auto& node : root_tree) {
        if (tag(node) == "symbol") ++symbols;
        if (tag(node) == "sheet") ++sheets;
    }
    CHECK(symbols == 1);
    CHECK(sheets == 3);
    // Both instances keep their references in the shared file.
    CHECK(files[1].text.find("\"R101\"") != std::string::npos);
    CHECK(files[1].text.find("\"R201\"") != std::string::npos);

    HierarchyCopy copy;
    for (const auto& file : files) {
        std::ofstream out(file.path.empty() ? copy.root : copy.dir / file.path, std::ios::binary);
        out << file.text;
    }
    json again = ki::import_kicad_sch(copy.root.u8string());
    ki::assign_uuids(again);
    const auto second = ki::write_kicad_sch_files(again);
    REQUIRE(second.size() == files.size());
    for (std::size_t i = 0; i < files.size(); ++i) CHECK(second[i].text == files[i].text);
    CHECK(connectivity(again) == connectivity(doc));
}

TEST_CASE("instances of one sheet file share it: only references and units differ") {
    json doc = ki::import_kicad_sch((hierarchy_fixture() / "hierarchy.kicad_sch").u8string());
    for (auto& symbol : doc["symbols"]) {
        if (symbol["ref"] == "R201") symbol["ref"] = "R299";      // the second instance
        if (symbol["ref"] == "R101") symbol["value"] = "2k2";     // the first instance
    }
    ki::assign_uuids(doc);
    auto files = ki::write_kicad_sch_files(doc);
    REQUIRE(files.size() == 4);
    CHECK(files[1].text.find("\"R101\"") != std::string::npos);
    CHECK(files[1].text.find("\"R299\"") != std::string::npos);
    CHECK(files[1].text.find("\"R201\"") == std::string::npos);
    CHECK(files[1].text.find("\"2k2\"") != std::string::npos);
    ki::SheetTexts texts;
    for (std::size_t i = 1; i < files.size(); ++i) texts[files[i].path] = files[i].text;
    const json again = ki::import_kicad_sch(files[0].text, &texts);
    const auto refs = refs_by_sheet(again);
    CHECK(refs.count("R299"));
    CHECK(refs.count("R101"));
    CHECK_FALSE(refs.count("R201"));
    for (const auto& symbol : again["symbols"])
        if (symbol["ref"] == "R299") CHECK(symbol["value"] == "2k2");  // the copy follows the file

    // An edit to a later instance cannot be written into the shared file: refuse it.
    for (auto& symbol : doc["symbols"]) if (symbol["ref"] == "R299") symbol["value"] = "1k";
    CHECK_THROWS_WITH_AS(ki::write_kicad_sch_files(doc),
                         doctest::Contains("is another instance of amp.kicad_sch"), std::runtime_error);
}

TEST_CASE("a missing sub-sheet file is reported and left alone") {
    HierarchyCopy copy;
    fs::remove(copy.dir / "sub" / "filt.kicad_sch");
    json doc = ki::import_kicad_sch(copy.root.u8string());
    REQUIRE(doc["warnings"].size() == 1);
    CHECK(doc["warnings"][0] == "kicad_missing_sheet: sub/filt.kicad_sch");
    CHECK_FALSE(refs_by_sheet(doc).count("R401"));
    ki::assign_uuids(doc);
    for (const auto& file : ki::write_kicad_sch_files(doc)) CHECK(file.path != "sub/filt.kicad_sch");
}

TEST_CASE("a sub-sheet on another computer is reported, not opened") {
    HierarchyCopy copy;
    const fs::path psu = copy.dir / "sub" / "psu.kicad_sch";
    std::ifstream in(psu);
    std::string text((std::istreambuf_iterator<char>(in)), {});
    in.close();
    const std::string local = "\"filt.kicad_sch\"";
    const std::size_t at = text.find(local);
    REQUIRE(at != std::string::npos);
    text.replace(at, local.size(), "\"//server.invalid/share/filt.kicad_sch\"");
    std::ofstream(psu) << text;
    const json doc = ki::import_kicad_sch(copy.root.u8string());
    REQUIRE(doc["warnings"].size() == 1);
    CHECK(doc["warnings"][0].get<std::string>().find("kicad_network_sheet_refused") == 0);
    CHECK_FALSE(refs_by_sheet(doc).count("R401"));
}

TEST_CASE("saving a hierarchical schematic session writes changed sub-sheets only") {
    using namespace chudware::ecad;
    HierarchyCopy copy;
    const json opened = ecad_open(copy.root.u8string());
    const std::string id = opened["doc_id"];
    struct Close {
        std::string id;
        ~Close() { ecad_close(id); }
    } close{id};
    std::string r301;
    for (const auto& symbol : opened["tree"]["symbols"]) if (symbol["ref"] == "R301") r301 = symbol["id"];
    REQUIRE_FALSE(r301.empty());
    const auto stamp = [&](const char* file) { return fs::last_write_time(copy.dir / file); };
    ecad_save(id, "");  // the first save rewrites the hand-written files in Chudware's layout
    const auto amp_before = stamp("amp.kicad_sch");
    ecad_apply_ops(id, -1, json::array({{{"op", "sch_edit_symbol"}, {"id", r301}, {"value", "330"}}}));
    ecad_save(id, "");
    CHECK(stamp("amp.kicad_sch") == amp_before);  // unchanged sheets are not rewritten
    const json psu = ki::import_kicad_sch(copy.root.u8string());
    for (const auto& symbol : psu["symbols"]) if (symbol["ref"] == "R301") CHECK(symbol["value"] == "330");

    // A sub-sheet changed in KiCad is seen, and not overwritten by a stale session.
    ecad_apply_ops(id, -1, json::array({{{"op", "sch_edit_symbol"}, {"id", r301}, {"value", "470"}}}));
    { std::ofstream out(copy.dir / "sub" / "psu.kicad_sch", std::ios::app); out << "\n"; }
    CHECK(ecad_tree(id)["file_changed"] == true);
    CHECK_THROWS(ecad_save(id, ""));

    // A recovery snapshot carries its sub-sheets and reopens whole.
    const fs::path recovery = copy.dir / "recovery";
    fs::create_directories(recovery);
    const json snapshot = ecad_save(id, "", json{{"recovery_dir", recovery.u8string()}});
    const json restored = ecad_open(snapshot["path"].get<std::string>());
    Close close_restored{restored["doc_id"]};
    CHECK(restored["tree"]["sheets"].size() == 5);
    bool found = false;
    for (const auto& symbol : restored["tree"]["symbols"])
        if (symbol["ref"] == "R301") found = symbol["value"] == "470";
    CHECK(found);
}
