// A result from linear elements is recognised wherever the app shows it, and a new solve of the
// same study does not keep the mark.
#include "ui/sim/draft_note.h"

#include <cstdio>

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "Failed: %s\n", #__VA_ARGS__); return 1; } } while (0)

using nlohmann::json;
namespace dn = ui::draftnote;

int main() {
    const std::string linear = "Draft: linear elements read too low.";
    const std::string unknown = "Element type not recorded, so these numbers may be far too low.";

    // A new draft from the solver, and a quadratic result.
    CHECK(dn::text({{"max_von_mises_mpa", 20.0}, {"draft", linear}}) == linear);
    CHECK(dn::text({{"max_von_mises_mpa", 20.0}, {"min_fos", 2.0}}).empty());
    CHECK(dn::text(json()).empty() && dn::text(json(3)).empty() && dn::text({{"draft", 1}}).empty());

    // Saved studies: linear elements, elements not recorded, quadratic ones.
    const json old = {{"mesh_order", 1}, {"result_summary", "Max von Mises 20 MPa"}, {"results", {{"draft", linear}}}};
    CHECK(dn::ofStudy(old) == linear && std::string(dn::chip(linear)) == "Draft");
    CHECK(dn::ofStudy({{"results", {{"draft", unknown}}}}) == unknown &&
          std::string(dn::chip(unknown)) == "Solve again");
    const json quadratic = {{"mesh", "tet10"}, {"results", {{"min_fos", 2.0}}}};
    CHECK(dn::ofStudy(quadratic).empty() && dn::ofStudy({{"mesh_order", 1}}).empty() && dn::ofStudy(json()).empty());

    // The one-line result keeps stress and movement.
    CHECK(dn::withoutSafety("Max von Mises 20 MPa \xc2\xb7 max displacement 0.1 mm \xc2\xb7 min FoS 15+") ==
          "Max von Mises 20 MPa \xc2\xb7 max displacement 0.1 mm");
    CHECK(dn::withoutSafety("max vM 20 MPa | max disp 0.1 mm | min FoS 2") == "max vM 20 MPa | max disp 0.1 mm");
    CHECK(dn::withoutSafety("Max von Mises 20 MPa") == "Max von Mises 20 MPa");

    // Only fields that judge the part are hidden.
    for (const char* field : {"fos", "fos_tresca", "fos_rankine", "fatigue_fos", "life_log10"})
        CHECK(dn::judges(field));
    for (const char* field : {"von_mises", "tresca", "displacement_mag", "temperature", "mode_amplitude"})
        CHECK(!dn::judges(field));

    // Topology runs without stress or movement need no static check.
    for (const char* physics : {"structural", "modal", "buckling", "thermomechanical", "multiphysics"})
        CHECK(dn::checkOptimized(physics));
    for (const char* physics : {"thermal", "flow", "cht"})
        CHECK(!dn::checkOptimized(physics));

    // Solved again with quadratic elements: the mark goes, unmarked results of a tool stay.
    json study = old;
    dn::keep(study, "tet10", "");
    CHECK(!study.contains("results") && study["result_mesh_type"] == "tet10");
    study = quadratic;
    dn::keep(study, "tet10", "");
    CHECK(study["results"] == quadratic["results"]);
    // Solved with linear elements: older numbers with a safety factor go, the mark is saved.
    dn::keep(study, "tet4", linear);
    CHECK(study["results"] == json({{"draft", linear}}) && study["result_mesh_type"] == "tet4");
    // A run that fails leaves neither the mark nor the element type.
    dn::forget(study);
    CHECK(!study.contains("results") && !study.contains("result_mesh_type"));
    json empty;
    dn::keep(empty, "tet4", linear);
    CHECK(empty.is_null());
    return 0;
}
