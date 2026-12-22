// core/tests/test_materials.cpp — unified material registry (OCCT-free): alias
// resolution, the FEA legacy-shape seam, the CAM fold-in seam, plus a GOLDEN replay of
// tests/data/materials.json. The golden was generated from the retired Python oracle;
// its generator went with it, so a deliberate registry change updates the affected
// expected results in that file by hand. The registry read is pointed at the
// source-tree core/data/materials/registry.json.
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>
#include "util/source_paths.h"

#include <cstdlib>
#include <fstream>

#include "environment_test_support.h"
#include "materials/materials.h"

using namespace chudware::materials;
using nlohmann::json;

int main(int argc, char** argv) {
    chudware::test::setEnvironment("CHUDWARE_MATERIALS_REGISTRY",
                                    chudware::source::materialsRegistry);
    doctest::Context ctx(argc, argv);
    return ctx.run();
}

TEST_CASE("registry loads and resolves aliases (case/whitespace-insensitive)") {
    REQUIRE(available());
    CHECK(resolve_key("6061") == "aluminum_6061_t6");
    CHECK(resolve_key(" Aluminium 6061-T6 ") == resolve_key("6061"));  // canonical name
    CHECK(resolve_key("6061-T6") == resolve_key("6061"));              // alias
    // a hand designer asked for plain "Spring steel" and was refused
    CHECK(resolve_key("Spring steel") == "steel_c75s_hardened_spring_strip");
    CHECK(resolve_key("spring wire") == "steel_en10270_1_dh_bezinal");
    // Spellings built from a registry key or a drawing note, not published anywhere.
    CHECK(resolve_key("al_5052_h32") == "aluminum_5052_h32_sheet");
    CHECK(resolve_key("Al 6061-T6") == resolve_key("6061"));
    CHECK(resolve_key("aluminium_7075_t6") == resolve_key("7075-T6"));
    CHECK(resolve_key("al_5052_h99").empty());  // a temper we do not have is not guessed
    CHECK(resolve_key("unobtanium-9000").empty());
    CHECK(resolve_key("").empty());

    const json rec = get("6061");
    REQUIRE(rec.is_object());
    CHECK(rec["key"] == resolve_key("6061"));
    CHECK(rec.contains("mechanical"));
    CHECK(rec["mechanical"].contains("E_mpa"));

    CHECK(get("unobtanium-9000").is_null());
    CHECK(density("pla").is_number());
    CHECK(density("unobtanium-9000").is_null());
}

TEST_CASE("custom keys are self-describing user materials") {
    const std::string key = resolve_key(" Custom:LiPo 4S 850 ; rho=1.95 ; mass_g=107 ");
    CHECK(key == "custom:lipo 4s 850;rho=1.95;mass_g=107");
    CHECK(resolve_key(key) == key);
    const json rec = get(key);
    REQUIRE(rec.is_object());
    CHECK(rec["key"] == key);
    CHECK(rec["mechanical"]["density_g_cm3"] == 1.95);
    CHECK(rec["constitutive_model"] == "custom_density_only");
    CHECK(rec["provenance"]["source_type"] == "user");
    CHECK(rec["target_mass_g"] == 107);
    CHECK(density(key) == 1.95);

    const json solid = get("custom:g10 plate;rho=1.89;E=18000;nu=0.13;yield=250;uts=300");
    REQUIRE(solid.is_object());
    CHECK_FALSE(solid.contains("constitutive_model"));
    CHECK(solid["mechanical"]["E_mpa"] == 18000);
    CHECK(solid["mechanical"]["ultimate_mpa"] == 300);

    for (const char* bad : {"custom:", "custom:x", "custom:x;rho=0", "custom:x;rho=30",
                            "custom:x;rho=abc", "custom:x;rho=1;E=1000",
                            "custom:x;rho=1;E=1000;nu=0.6;yield=5", "custom:x;rho=1;foo=2",
                            "custom:x;rho=1;rho=2", "custom:x;rho=1;uts=5"}) {
        CHECK_MESSAGE(resolve_key(bad).empty(), bad);
        CHECK_MESSAGE(get(bad).is_null(), bad);
    }
}

TEST_CASE("FEA seam: legacy _MATERIALS / _MATERIAL_ALIASES shapes") {
    const json table = fea_table();
    REQUIRE(table.is_object());
    REQUIRE(table.contains("steel"));  // the legacy friendly default
    const json row = table["steel"];
    for (const char* f : {"name", "E_mpa", "nu", "density_g_cm3", "yield_mpa",
                          "ultimate_mpa", "endurance_mpa"})
        CHECK(row.contains(f));
    const json aliases = fea_aliases();
    CHECK(aliases.is_object());
}

TEST_CASE("CAM seam: fold-in data + CuttingDB group id") {
    const json cam = cam_data("6061");
    REQUIRE(cam.is_object());
    CHECK(cam.contains("id"));
    CHECK(cam_material_id("6061") == cam["id"].get<std::string>());
    CHECK(cam_data("pla").is_null());  // registry material without a cam section
    CHECK(cam_material_id("pla").empty());
    CHECK(cam_material_id("unobtanium-9000").empty());
    const json all = cam_materials();
    REQUIRE(all.is_object());
    CHECK(all.contains("aluminum_6061_t6"));
    for (auto it = all.begin(); it != all.end(); ++it) CHECK(it->contains("id"));
}

TEST_CASE("dispatch: ownership + envelope") {
    json result;
    std::string err;
    CHECK_FALSE(call("not_ours", json::object(), result, err));
    CHECK(call("material_density", json::parse(R"({"name":"pla"})"), result, err));
    CHECK(result["ok"] == true);
    CHECK(result["result"].is_number());
    CHECK(call("material_get", json::parse(R"({"name":"unobtanium-9000"})"), result, err));
    CHECK(result["result"].is_null());  // Python None -> JSON null
}

TEST_CASE("golden parity: every oracle fixture deep-equals (tests/data/materials.json)") {
    std::ifstream f(chudware::source::path("core/tests/data/materials.json"));
    REQUIRE_MESSAGE(f.good(), "materials.json golden not found in core/tests/data");
    const json cases = json::parse(f);
    for (const json& c : cases) {
        CAPTURE(c["name"]);
        json result;
        std::string err;
        REQUIRE(call(c["method"].get<std::string>(), c["params"], result, err));
        CHECK_MESSAGE(result == c["result"],
                      "parity diff\n  got: " << result.dump() << "\n  oracle: "
                                              << c["result"].dump());
    }
}
