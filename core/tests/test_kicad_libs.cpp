#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "ecad/kicad.h"
#include "ecad/kicad_libs.h"
#include "ecad/library.h"
#include "ecad/netlist.h"
#include "ecad/ops.h"
#include "ecad/schema.h"
#include "ecad/symlib.h"

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>

namespace fs = std::filesystem;
using nlohmann::json;
namespace libs = chudware::ecad::kicad_libs;

namespace {
void set_env(const char* key, const std::string& value) {
#ifdef _WIN32
    _putenv_s(key, value.c_str());
#else
    setenv(key, value.c_str(), 1);
#endif
}
void unset_env(const char* key) {
#ifdef _WIN32
    _putenv_s(key, "");
#else
    unsetenv(key);
#endif
}
struct Env {
    std::string key, previous;
    bool present;
    Env(const char* name, const std::string& value) : key(name), present(std::getenv(name) != nullptr) {
        if (present) previous = std::getenv(name);
        set_env(name, value);
    }
    ~Env() { if (present) set_env(key.c_str(), previous); else unset_env(key.c_str()); }
};
struct TempDir {
    fs::path path = fs::temp_directory_path() /
        ("chudware-kicad-libs-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    TempDir() { fs::create_directories(path); }
    ~TempDir() { libs::set_project_dir(""); std::error_code ec; fs::remove_all(path, ec); }
};
void put(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}
int count_tag(const json& node, const char* tag) {
    if (!node.is_array()) return 0;
    int count = !node.empty() && node[0] == tag ? 1 : 0;
    for (const auto& child : node) if (child.is_array()) count += count_tag(child, tag);
    return count;
}
const json* find_tag(const json& node, const char* tag) {
    if (!node.is_array()) return nullptr;
    for (const auto& child : node)
        if (child.is_array() && !child.empty() && child[0] == tag) return &child;
    return nullptr;
}
}  // namespace

#ifdef _WIN32
TEST_CASE("a KiCad installed for one user only is found") {
    TempDir temp;
    const fs::path bin = temp.path / "Programs" / "KiCad" / "10.0" / "bin";
    fs::create_directories(bin);
    fs::copy_file(fs::path(std::getenv("SystemRoot")) / "System32" / "where.exe",
                  bin / "kicad-cli.exe");
    Env cli("CHUDWARE_KICAD_CLI", ""), dir("CHUDWARE_KICAD_DIR", "");
    Env path("PATH", ""), local("LOCALAPPDATA", temp.path.string());
    CHECK(fs::equivalent(libs::detect().cli, bin / "kicad-cli.exe"));
}
#endif

TEST_CASE("installed KiCad libraries resolve and search actual parts") {
    const auto found = libs::detect();
    if (!found.found || found.symbol_dir.empty()) {
        MESSAGE("KiCad is not installed; skipping its libraries");
        return;
    }
    TempDir temp;
    Env config("XDG_CONFIG_HOME", (temp.path / "config").string());
    Env cli("CHUDWARE_KICAD_CLI", found.cli);
    Env root("CHUDWARE_KICAD_DIR", fs::path(found.cli).parent_path().parent_path().string());
    Env symbols("KICAD10_SYMBOL_DIR", found.symbol_dir);
    Env footprints("KICAD10_FOOTPRINT_DIR", found.footprint_dir);
    Env templates("KICAD10_TEMPLATE_DIR", found.template_dir);
    libs::set_project_dir("");
    const auto install = libs::detect();
    REQUIRE(install.found);
    CHECK(install.version.rfind("10.", 0) == 0);
    CHECK(install.cli == found.cli);
    CHECK(install.symbol_dir == found.symbol_dir);
    const auto resistor = libs::symbol_sexpr("Device:R");
    REQUIRE(resistor.has_value());
    CHECK((*resistor)[0] == "symbol");
    CHECK((*resistor)[1] == "R");
    CHECK(count_tag(*resistor, "pin") == 2);
    const auto footprint = libs::footprint_sexpr("Resistor_SMD:R_0603_1608Metric");
    REQUIRE(footprint.has_value());
    CHECK((*footprint)[0] == "footprint");
    CHECK(count_tag(*footprint, "pad") == 2);
    CHECK(chudware::ecad::symlib::resolve_symbol("Device:R")["pins"].size() == 2);
    const json native_fp = chudware::ecad::library::resolve_footprint(
        "Resistor_SMD:R_0603_1608Metric");
    CHECK(native_fp["pads"].size() == 2);
    CHECK(native_fp["pads"][0]["size"] == json::array({0.8, 0.95}));
    CHECK(native_fp["model_3d"] ==
          "${KICAD10_3DMODEL_DIR}/Resistor_SMD.3dshapes/R_0603_1608Metric.step");
    CHECK(native_fp["model_3d_transform"]["scale"] == json::array({1.0, 1.0, 1.0}));
    bool has_courtyard = false;
    for (const json& graphic : native_fp["graphics"])
        if (graphic.value("layer", std::string()) == "F.CrtYd") has_courtyard = true;
    CHECK(has_courtyard);
    // A mounting hole is not a part to buy or to place; KiCad marks it on both sides.
    const std::string hole_id = "MountingHole:MountingHole_3.2mm_M3";
    const json holes = chudware::ecad::apply_ops(
        chudware::ecad::schema::new_board("holes"),
        json::array({json{{"op", "pcb_add_footprint"}, {"fpid", hole_id}, {"ref", "H1"},
                          {"def", chudware::ecad::library::resolve_footprint(hole_id)},
                          {"pos", json::array({5, 5})}}}))["doc"];
    CHECK(holes["footprints"][0]["attr"] == "other");
    CHECK(holes["footprints"][0]["attr_flags"] ==
          json::array({"exclude_from_pos_files", "exclude_from_bom"}));
    json saved_holes = holes;
    chudware::ecad::kicad::assign_uuids(saved_holes);
    const std::string hole_text = chudware::ecad::kicad::write_kicad_pcb(saved_holes);
    CHECK(hole_text.find("(attr exclude_from_pos_files exclude_from_bom)") != std::string::npos);
    CHECK(chudware::ecad::kicad::import_kicad_pcb(hole_text)["footprints"][0]["attr_flags"] ==
          holes["footprints"][0]["attr_flags"]);
    const json hole_symbol = chudware::ecad::apply_ops(
        chudware::ecad::schema::new_schematic("holes"),
        json::array({json{{"op", "sch_add_symbol"}, {"libid", "Mechanical:MountingHole"},
                          {"pos", json::array({0, 0})}}}))["doc"];
    CHECK(hole_symbol["symbols"][0]["in_bom"] == false);
    const json schematic = chudware::ecad::apply_ops(
        chudware::ecad::schema::new_schematic("simulation defaults"),
        json::array({json{{"op", "sch_add_symbol"}, {"libid", "Device:D"},
                          {"pos", json::array({0, 0})},
                          {"fields", json{{"Sim.Params", "is=2n"}}}}}))["doc"];
    REQUIRE(schematic["symbols"].size() == 1);
    CHECK(schematic["symbols"][0]["fields"]["Sim.Device"] == "D");
    CHECK(schematic["symbols"][0]["fields"]["Sim.Pins"] == "1=K 2=A");
    CHECK(schematic["symbols"][0]["fields"]["Sim.Params"] == "is=2n");
    const json netlist = chudware::ecad::build_netlist(schematic);
    REQUIRE(netlist["components"].size() == 1);
    CHECK(netlist["components"][0]["fields"]["Sim.Device"] == "D");
    CHECK_FALSE(libs::search_symbols("opamp", 10).empty());
    const auto exact = libs::search_symbols("Device:R", 10);
    REQUIRE_FALSE(exact.empty());
    CHECK(exact[0]["libid"] == "Device:R");
    {
        Env override_dir("KICAD10_SYMBOL_DIR", temp.path.string());
        CHECK(libs::detect().symbol_dir == temp.path.string());
    }
    std::error_code symlink_error;
    const fs::path alternate_cli = temp.path / "custom-kicad-cli";
    fs::create_symlink(found.cli, alternate_cli, symlink_error);
    if (!symlink_error) {
        Env cli_override("CHUDWARE_KICAD_CLI", alternate_cli.string());
        const auto custom = libs::detect();
        CHECK(custom.found);
        CHECK(custom.cli == alternate_cli.string());
    }
}

TEST_CASE("project library tables override globals and derived symbols flatten") {
    TempDir temp;
    const fs::path project = temp.path / "project";
    const fs::path templates = temp.path / "template";
    const fs::path global = temp.path / "global";
    Env config("XDG_CONFIG_HOME", (temp.path / "config").string());
    Env appdata("APPDATA", (temp.path / "appdata").string());
    Env home("HOME", (temp.path / "home").string());
    Env symbol_dir("KICAD10_SYMBOL_DIR", global.string());
    Env template_dir("KICAD10_TEMPLATE_DIR", templates.string());
    put(templates / "sym-lib-table", "(sym_lib_table (lib (name Demo) (type KiCad) (uri \"${KICAD10_SYMBOL_DIR}/global.kicad_sym\")))");
    put(templates / "fp-lib-table", "(fp_lib_table)");
    put(global / "global.kicad_sym", "(kicad_symbol_lib (symbol \"Base\" (property \"Description\" \"global\")))");
    put(project / "sym-lib-table", "(sym_lib_table (lib (name Demo) (type KiCad) (uri \"${KIPRJMOD}/local.kicad_sym\")))");
    put(project / "fp-lib-table", "(fp_lib_table (lib (name Board) (type KiCad) (uri \"$(KIPRJMOD)/Board.pretty\")))");
    put(project / "local.kicad_sym", R"((kicad_symbol_lib
      (symbol "Base" (property "Reference" "U") (property "Description" "parent opamp")
        (property "ki_keywords" "precision analog")
        (symbol "Base_1_1" (pin passive line (name "A") (number "1"))
                           (pin passive line (name "B") (number "2"))))
      (symbol "Derived" (extends "Base") (property "Value" "Derived"))
      (symbol "Override" (extends "Derived") (property "ki_keywords" "custom")
        (symbol "Override_1_1" (pin input line (name "Signal") (number "3"))))
    ))");
    const fs::path mod = project / "Board.pretty" / "Part.kicad_mod";
    put(mod, "(footprint \"Part\" (descr \"precision part\") (tags \"analog\") (pad \"1\" smd rect) (pad \"2\" smd rect))");
    libs::set_project_dir(project.string());
    const auto node = libs::symbol_sexpr("Demo:Derived");
    REQUIRE(node.has_value());
    CHECK((*node)[1] == "Derived");
    CHECK(find_tag(*node, "extends") == nullptr);
    CHECK(count_tag(*node, "pin") == 2);
    const json* unit = find_tag(*node, "symbol");
    REQUIRE(unit != nullptr);
    CHECK((*unit)[1] == "Derived_1_1");
    const auto hits = libs::search_symbols("precision", 10);
    REQUIRE(hits.size() == 2);
    CHECK(hits[0]["pin_count"] == 2);
    CHECK(hits[1]["pin_count"] == 2);
    const auto custom = libs::search_symbols("custom", 10);
    REQUIRE(custom.size() == 1);
    CHECK(custom[0]["description"] == "parent opamp");
    CHECK(custom[0]["pin_count"] == 1);
    const auto overridden = libs::symbol_sexpr("Demo:Override");
    REQUIRE(overridden.has_value());
    CHECK(count_tag(*overridden, "pin") == 1);
    const json* custom_unit = find_tag(*overridden, "symbol");
    REQUIRE(custom_unit != nullptr);
    CHECK((*custom_unit)[2] == json::array({"pin", "input", "line",
          json::array({"name", "Signal"}), json::array({"number", "3"})}));
    const auto found = libs::search_footprints("analog", 10);
    REQUIRE(found.size() == 1);
    CHECK(found[0]["fpid"] == "Board:Part");
    CHECK(found[0]["pad_count"] == 2);
    const auto all = libs::libraries();
    bool project_scope = false;
    for (const auto& lib : all["symbol"])
        if (lib["nickname"] == "Demo") project_scope = lib["scope"] == "project";
    CHECK(project_scope);
    const fs::path symbol_file = project / "local.kicad_sym";
    put(symbol_file, "(kicad_symbol_lib (symbol \"Revised\" "
                     "(property \"Description\" \"changed symbol\")))");
    fs::last_write_time(symbol_file, fs::last_write_time(symbol_file) + std::chrono::seconds(2));
    const auto changed_symbols = libs::search_symbols("changed symbol", 10);
    REQUIRE(changed_symbols.size() == 1);
    CHECK(changed_symbols[0]["libid"] == "Demo:Revised");
    CHECK_FALSE(libs::symbol_sexpr("Demo:Derived").has_value());
    put(mod, "(footprint \"Part\" (descr \"revised\") (pad \"1\" smd rect))");
    fs::last_write_time(mod, fs::last_write_time(mod) + std::chrono::seconds(2));
    const auto revised = libs::search_footprints("revised", 10);
    REQUIRE(revised.size() == 1);
    CHECK(revised[0]["pad_count"] == 1);
    libs::set_project_dir("");
    const auto global_base = libs::search_symbols("global", 10);
    REQUIRE(global_base.size() == 1);
    CHECK(global_base[0]["libid"] == "Demo:Base");
}

TEST_CASE("a project library table reads no other environment variable and no other computer") {
    TempDir temp;
    const fs::path project = temp.path / "project";
    fs::create_directories(project);
    put(project / "local.kicad_sym", "(kicad_symbol_lib)");
    Env appdata("APPDATA", (temp.path / "none").string());
    Env config("XDG_CONFIG_HOME", (temp.path / "none").string());
    Env secret("CHUDWARE_TEST_SECRET", "do-not-expand");
    Env token("KICAD_API_TOKEN", "do-not-expand");
    Env custom("KICAD8_SYMBOL_DIR", project.string());
    put(project / "sym-lib-table", R"((sym_lib_table
        (lib (name A) (type KiCad) (uri "${CHUDWARE_TEST_SECRET}/a.kicad_sym"))
        (lib (name B) (type KiCad) (uri "%CHUDWARE_TEST_SECRET%/a.kicad_sym"))
        (lib (name C) (type KiCad) (uri "$(KICAD_API_TOKEN)/a.kicad_sym"))
        (lib (name D) (type KiCad) (uri "//server.invalid/s/a.kicad_sym"))
        (lib (name E) (type KiCad) (uri "${KICAD8_SYMBOL_DIR}/local.kicad_sym"))
        (lib (name F) (type KiCad) (uri "${KIPRJMOD}/local.kicad_sym"))))");
    libs::set_project_dir(project.string());
    const json symbols = libs::libraries()["symbol"];
    CHECK(symbols.dump().find("do-not-expand") == std::string::npos);
    CHECK(symbols.dump().find("server.invalid") == std::string::npos);
    int readable = 0;
    for (const auto& lib : symbols)
        if (lib["scope"] == "project" && fs::path(lib["uri"].get<std::string>()) ==
                                             (project / "local.kicad_sym").lexically_normal())
            ++readable;
    CHECK(readable == 2);
}

TEST_CASE("catalog entries span read buffers and keep their own geometry") {
    namespace kicad = chudware::ecad::kicad;
    namespace symlib = chudware::ecad::symlib;
    TempDir temp;
    Env config("XDG_CONFIG_HOME", (temp.path / "config").string());
    Env appdata("APPDATA", (temp.path / "appdata").string());
    Env home("HOME", (temp.path / "home").string());
    Env templates("KICAD10_TEMPLATE_DIR", temp.path.string());
    put(temp.path / "sym-lib-table", R"((sym_lib_table (lib (name Local) (uri "parts.kicad_sym"))))");
    const auto file = temp.path / "parts.kicad_sym";

    std::string source = "(kicad_symbol_lib (version 20241209)\r\n";
    source.resize(65535, ' ');
    const std::string base = std::string(R"PART((symbol "Basic"
      (property "Reference" "U") (property "Description" "A \"quoted\" (pair)")
      (property "ki_keywords" "extra needle")
      (symbol "Basic_1_1" (pin input line (name "IN") (number "1"))
        (text ")PART") + std::string(150000, 'x') + R"PART("))
      (embedded_files (file (data |opaque ) (( " data|)))))PART";
    put(file, source + base + R"(
      (symbol "Derived" (extends "Basic") (property "Value" "beta"))
      (symbol "Other" (power) (property "Description" "needle"))
      (symbol "CycleA" (extends "CycleB"))
      (symbol "CycleB" (extends "CycleA"))
      (symbol "Unknown" (extends "Absent"))
    ))");
    const auto pinned = libs::symbol_libraries();
    REQUIRE(pinned.size() == 1);
    REQUIRE(pinned[0].symbols->size() == 3);
    CHECK(pinned[0].symbols->at(0).description == "A \"quoted\" (pair)");
    CHECK(pinned[0].symbols->at(1).pin_count == 1);
    CHECK(pinned[0].symbols->at(2).power);
    CHECK_FALSE(libs::symbol_sexpr("Local:CycleA"));
    CHECK_FALSE(libs::symbol_sexpr("Local:Unknown"));
    const auto raw = libs::symbol_sexpr("Local:Basic");
    REQUIRE(raw.has_value());
    CHECK(*raw == kicad::sexpr_parse(base));
    const auto derived = libs::symbol_sexpr("Local:Derived");
    REQUIRE(derived.has_value());
    CHECK(count_tag(*derived, "text") == 1);
    CHECK(count_tag(*derived, "pin") == 1);

    const auto all = symlib::symbol_catalog();
    std::size_t total = 0;
    const auto first = symlib::symbol_catalog(1, &total);
    REQUIRE(first.size() == 1);
    CHECK(total == all.size());
    CHECK(first[0] == all.at(0));
    const auto matches = symlib::search_symbols("NEEDLE", 0);
    const auto top = symlib::search_symbols("needle", 2);
    REQUIRE(matches.at("count").get<int>() >= 3);
    REQUIRE(top.at("count") == 2);
    CHECK(top.at("symbols")[0] == matches.at("symbols")[0]);
    CHECK(top.at("symbols")[1] == matches.at("symbols")[1]);

    put(file, "(kicad_symbol_lib (symbol \"Truncated\")");
    CHECK_FALSE(libs::symbol_sexpr("Local:Basic"));
    CHECK_FALSE(libs::symbol_sexpr("Local:Truncated"));
    put(file, "(kicad_symbol_lib (symbol \"Last\" (property \"Description\" \"new\")))");
    REQUIRE(libs::symbol_sexpr("Local:Last").has_value());
    CHECK(pinned[0].symbols->at(2).name == "Other");
}

TEST_CASE("library indexing validates skipped geometry and counts only lists") {
    namespace kicad = chudware::ecad::kicad;
    const auto data = kicad::library_metadata(R"FP((footprint "P" (descr "pad (pad) \"")
        (embedded_files (data |(pad) (pin)|)) (pad "1") (group (pad "2"))))FP");
    CHECK(data.pads == 2);
    CHECK(count_tag(data.node, "pad") == 0);
    for (const auto* bad : {"", ")", "(symbol S (pin)", "(symbol S) extra",
                            "(symbol S (text \"oops))", "(footprint M (data |unclosed))"}) {
        CHECK_THROWS_AS(kicad::library_metadata(bad), std::runtime_error);
    }
    const auto deep = std::string(129, '(') + std::string(129, ')');
    CHECK_THROWS_AS(kicad::library_metadata(deep), std::runtime_error);
    CHECK_THROWS_AS(kicad::sexpr_parse(deep), std::runtime_error);
}

TEST_CASE("parallel catalog reads keep project definitions and rank ties separate") {
    TempDir temp;
    const auto templates = temp.path / "templates";
    Env config("XDG_CONFIG_HOME", (temp.path / "config").string());
    Env appdata("APPDATA", (temp.path / "appdata").string());
    Env home("HOME", (temp.path / "home").string());
    Env template_dir("KICAD10_TEMPLATE_DIR", templates.string());
    put(templates / "sym-lib-table", R"((sym_lib_table (lib (name Z) (type KiCad) (uri "shared.kicad_sym"))))");
    put(templates / "fp-lib-table", R"((fp_lib_table (lib (name Z) (type KiCad) (uri "shared.pretty"))))");
    put(templates / "shared.kicad_sym", R"((kicad_symbol_lib (symbol "Probe" (property "Description" "shared"))))");
    put(templates / "shared.pretty" / "Probe.kicad_mod", R"((footprint "Probe" (descr "shared")))");
    for (const std::string name : {"left", "right"}) {
        const auto dir = temp.path / name;
        put(dir / "sym-lib-table", R"((sym_lib_table (lib (name A) (type KiCad) (uri "${KIPRJMOD}/part.kicad_sym"))))");
        put(dir / "fp-lib-table", R"((fp_lib_table (lib (name A) (type KiCad) (uri "${KIPRJMOD}/part.pretty"))))");
        put(dir / "part.kicad_sym", "(kicad_symbol_lib (symbol \"Probe\" (property \"Description\" \"" + name + "\")))");
        put(dir / "part.pretty" / "Probe.kicad_mod", "(footprint \"Probe\" (descr \"" + name + "\"))");
    }
    auto search = [&](const std::string& name) {
        libs::set_project_dir((temp.path / name).string());
        return json::array({libs::search_symbols("Probe", 10), libs::search_footprints("Probe", 10),
                            libs::symbol_catalog()});
    };
    for (int pass = 0; pass < 2; ++pass) {
        auto left = std::async(std::launch::async, search, "left");
        auto right = std::async(std::launch::async, search, "right");
        for (const std::string name : {"left", "right"}) {
            const auto results = name == "left" ? left.get() : right.get();
            for (std::size_t i = 0; i < results.size(); ++i) {
                const auto& hits = results[i];
                const char* key = i == 1 ? "fpid" : "libid";
                REQUIRE(hits.size() == 2);
                CHECK(hits[0][key] == "A:Probe");
                CHECK(hits[0]["description"] == name);
                CHECK(hits[1][key] == "Z:Probe");
                CHECK(hits[1]["description"] == "shared");
            }
        }
    }
}
