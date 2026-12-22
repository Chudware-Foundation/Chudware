// Siemens NX (.prt) import: format detection, the SPLMSSTR check, and the native lane on the
// corpora/nx_fixtures parts and assembly (minimal containers cut from the NIST MTC box assembly,
// see corpora/nx_fixtures/README.md). The native lane needs a JavaScript runtime; without one the
// geometry cases are skipped with a message, never passed.
#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <TopoDS_Shape.hxx>
#include <nlohmann/json.hpp>

#include "doc/formats.h"
#include "doc/op_error.h"
#include "doc/sldprt_native.h"
#include "util/platform_paths.h"

namespace fs = std::filesystem;
using namespace chudware::doc;

namespace {

fs::path fixture(const char* name) {
    return chudware::platform::developerSourceRoot() / "corpora" / "nx_fixtures" / name;
}

double volume(const TopoDS_Shape& s) {
    GProp_GProps g;
    BRepGProp::VolumeProperties(s, g);
    return g.Mass();
}

bool native_lane() {
    const std::string why = sldprt_native_unavailable_reason();
    if (!why.empty()) MESSAGE("native NX reader unavailable, skipped: " << why);
    return why.empty();
}

}  // namespace

TEST_CASE("an NX part file is detected by extension and signature") {
    CHECK(detect_format("bracket.prt") == "nx");
    CHECK(detect_format("BRACKET.PRT") == "nx");
    CHECK(is_nx_part_file(fixture("NIST mtc crada polycarb.prt").u8string()));

    // Creo/Pro/ENGINEER also writes .prt: it is refused with a pointer to STEP, not misread.
    const fs::path creo = fs::temp_directory_path() / "chudware_test_creo_like.prt";
    { std::ofstream(creo, std::ios::binary) << "#UGC:2 PART 1234 ..."; }
    CHECK_FALSE(is_nx_part_file(creo.u8string()));
    try {
        (void)resolve_nx_source(creo.u8string());
        FAIL("a non-NX .prt resolved");
    } catch (const OpError& e) {
        CHECK(std::string(e.what()).find("not a Siemens NX part file") != std::string::npos);
    }
    std::error_code ec;
    fs::remove(creo, ec);
}

TEST_CASE("an NX part's partition solid imports as exact B-rep") {
    if (!native_lane()) return;
    const SolidWorksSource src = resolve_nx_source(fixture("NIST mtc crada polycarb.prt").u8string());
    CHECK(src.format == "step");
    CHECK(src.fidelity == "exact_native_brep");
    CHECK(src.provenance.at("nx").at("transmit") == "partition");
    const auto bodies = import_bodies(src.path, src.format);
    REQUIRE(bodies.size() == 1);
    // the window as NX keeps it (OCCT on the converted STEP, cross-checked on the NIST file)
    CHECK(volume(bodies[0].second) == doctest::Approx(17025.668).epsilon(1e-6));
}

TEST_CASE("an NX part carries NX's own feature records for recognition") {
    if (!native_lane()) return;
    const SolidWorksSource src = resolve_nx_source(fixture("NIST mtc crada polycarb.prt").u8string());
    REQUIRE(src.provenance.contains("feature_hints"));
    std::ifstream in(fs::u8path(src.provenance.at("feature_hints").get<std::string>()));
    REQUIRE(in);
    const nlohmann::json h = nlohmann::json::parse(in);
    CHECK(h.at("format") == "chudware.nx_hints/1");
    // NX's feature tree, as the type names its UG_PART records carry
    std::map<std::string, int> types;
    for (const auto& t : h.at("feature_types")) ++types[t.get<std::string>()];
    CHECK(types["EXTRUDE"] == 1);
    CHECK(types["SIMPLE HOLE"] == 2);
    CHECK(types["CHAMFER"] == 1);
    CHECK(types["Pattern Feature"] == 2);
    // every face of the window names the NX feature that made it, and its surface in mm
    const auto& faces = h.at("faces");
    REQUIRE(faces.size() == 35);  // Parasolid faces; OCCT splits the periodic ones
    for (const auto& f : faces) {
        CHECK_FALSE(f.at("nx").empty());
        CHECK(f.contains("surf"));
    }
    // the chamfer NX applied: 0.25 mm both ways, on one face between two sides
    REQUIRE_FALSE(h.at("chamfers").empty());
    for (const auto& c : h.at("chamfers")) {
        CHECK(c.at("distances_mm")[0].get<double>() == doctest::Approx(0.25));
        CHECK(c.at("distances_mm")[1].get<double>() == doctest::Approx(0.25));
        CHECK(c.at("sides").size() == 2);
    }
}

TEST_CASE("an NX part stored only as a part transmit imports") {
    if (!native_lane()) return;
    const auto bodies = import_bodies(fixture("90591A141 HEX NUT.prt").u8string(), "nx");
    REQUIRE(bodies.size() == 1);
    CHECK(volume(bodies[0].second) == doctest::Approx(102.348).epsilon(1e-5));
}

TEST_CASE("a Unigraphics / NX 1-7 part (OLE2, stored transmits, no partition) imports every body") {
    // OLE2 compound file whose UG_PART stream holds two uncompressed part transmits: each is a
    // body of its own (the hex nut and the flat-head screw), and both are read.
    const std::string legacy = fixture("legacy two bodies.prt").u8string();
    CHECK(is_nx_part_file(legacy));
    if (!native_lane()) return;
    const SolidWorksSource src = resolve_nx_source(legacy);
    CHECK(src.fidelity == "exact_native_brep");
    const auto bodies = import_bodies(src.path, src.format);
    REQUIRE(bodies.size() == 2);
    double total = 0.0;
    for (const auto& [name, shape] : bodies) total += volume(shape);
    CHECK(total == doctest::Approx(102.348 + 141.398).epsilon(1e-5));
}

TEST_CASE("an NX assembly places its components and names the missing ones") {
    if (!native_lane()) return;
    // The fixture ships two of the assembly's eight component parts: its ten nuts and the window
    // are placed, the other six part files are reported missing.
    const SolidWorksSource src = resolve_nx_source(fixture("NIST mtc crada assembly.prt").u8string());
    REQUIRE(src.format == "nx_assembly");
    CHECK(src.provenance.at("missing").size() == 6);
    const auto bodies = import_bodies(src.path, src.format);
    REQUIRE(bodies.size() == 11);
    std::map<std::string, int> names;
    for (const auto& [name, shape] : bodies) ++names[name];
    CHECK(names.count("NIST mtc crada polycarb") == 1);
    CHECK(names.count("90591A141 HEX NUT") == 1);
    CHECK(names.count("90591A141 HEX NUT-10") == 1);
    double nuts = 0.0;
    for (const auto& [name, shape] : bodies)
        if (name.rfind("90591A141", 0) == 0) nuts += volume(shape);
    CHECK(nuts == doctest::Approx(10 * 102.348).epsilon(1e-5));
}
