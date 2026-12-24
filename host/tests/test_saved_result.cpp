// A saved study keeps its headline and the solver's warnings together, or neither.
#include "ui/sim/saved_result.h"

#include <cstdio>
#include <fstream>

#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "Failed: %s\n", #test); return 1; } } while (0)

using nlohmann::json;
namespace sr = ui::savedresult;

// A study saved by 0.3.11 has a headline and no version; solving it again makes it current, and it
// stays so when the document is saved and opened again.
static int oldResults() {
    json study = {{"type", "contact"}, {"result_summary", "Max von Mises 12 MPa"}, {"loads", json::array()}};
    CHECK(sr::old(sr::version(study)));
    CHECK(sr::old(sr::version({{"results", {{"dp_pa", 5.0}}}})));
    CHECK(sr::old(sr::version({{"result_version", "1"}})));
    CHECK(sr::old(sr::version(json())));
    // Saving it unsolved keeps it old.
    sr::setVersion(study, "Max von Mises 12 MPa", sr::version(study));
    CHECK(sr::old(sr::version(json::parse(study.dump()))));
    sr::setVersion(study, "Max von Mises 40 MPa", sr::kResultVersion);
    CHECK(!sr::old(sr::version(json::parse(study.dump()))));
    CHECK(!sr::old(sr::version({{"results", {{"result_version", sr::kResultVersion}}}})));
    // What the released 0.3.11 app saved after solving a contact and an airflow study.
    const json saved = json::parse(std::ifstream(CHUDWARE_OLD_STUDIES), nullptr, false);
    CHECK(saved.is_array() && saved.size() == 2);
    for (json one : saved) {
        const std::string headline = one.value("result_summary", "");
        CHECK(!headline.empty() && !sr::noResult(headline) && sr::old(sr::version(one)));
        sr::erase(one);  // solved again, saved, opened again
        one["result_summary"] = "Max von Mises 60 MPa";
        sr::setVersion(one, "Max von Mises 60 MPa", sr::kResultVersion);
        CHECK(!sr::old(sr::version(json::parse(one.dump()))));
    }
    // It is part of the result, not of the setup, and a failed run has none.
    CHECK(sr::setup(study) == json({{"type", "contact"}, {"loads", json::array()}}));
    sr::setVersion(study, "Run failed: no mesh", sr::kResultVersion);
    CHECK(!study.contains("result_version"));
    return 0;
}

int main() {
    if (oldResults()) return 1;
    const std::vector<std::string> said{"mesh_shape: the mesh misses the part", "Load 0: scaled"};
    // Solve, save, reopen: the text comes back unchanged.
    json record{{"name", "Static 1"}, {"result_summary", "min FoS 2.1"}, {"loads", json::array()}};
    sr::setWarnings(record, "min FoS 2.1", said);
    const json reopened = json::parse(record.dump());
    CHECK(sr::warnings(reopened) == said);
    // A solve without warnings leaves none behind from the one before.
    sr::setWarnings(record, "min FoS 3", {});
    CHECK(!record.contains("warnings"));
    // A run that gave no result does not carry an older result's warnings.
    for (const char* headline : {"Run failed: no mesh", "Run cancelled", "Contact: no pair",
                                 "Run discarded: the part or study setup changed. Run again."}) {
        CHECK(sr::noResult(headline));
        sr::setWarnings(record, headline, said);
        CHECK(!record.contains("warnings"));
    }
    CHECK(!sr::noResult("Lowest load factor 56.9"));
    // A setup change drops the number and its warnings, never the setup.
    json solved = reopened;
    solved["results"] = {{"min_fos", 2.1}};
    sr::erase(solved);
    CHECK(solved == json({{"name", "Static 1"}, {"loads", json::array()}}));
    // Copilot buckling records keep them inside the results; damaged records are no crash.
    CHECK(sr::warnings({{"results", {{"warnings", said}}}}) == said);
    // The flow solver's single text counts too, in its reply and in a copilot record.
    const std::vector<std::string> coarse{"coarse grid: thin features are under-resolved"};
    CHECK(sr::warnings({{"warning", coarse[0]}, {"cd", 1.2}}) == coarse);
    CHECK(sr::warnings({{"results", {{"warning", coarse[0]}}}}) == coarse);
    CHECK(sr::warnings({{"warning", ""}}).empty());
    // A flow study keeps the solver's notes on its accuracy too; a text that is already a
    // warning is not said twice.
    const std::vector<std::string> notes{"Expected drag error about 12%", coarse[0]};
    json flow = {{"type", "flow"}};
    sr::setWarnings(flow, "Drag 0.3 N", coarse, notes);
    CHECK(sr::notes(flow) == std::vector<std::string>{notes[0]});
    // A run compares the setup with the one it started from: everything the first run wrote is no
    // change, a real edit is. A mismatch discards the new result.
    const json before = {{"id", "s1"}, {"type", "flow"}, {"speed_mps", 5.0}, {"mesh_fineness", 0.5}};
    json after = before;
    after["result_summary"] = "Drag 0.3 N";
    sr::setWarnings(after, "Drag 0.3 N", coarse, notes);
    CHECK(after.contains("warnings") && after.contains("solver_notes"));
    CHECK(sr::setup(after) == sr::setup(before));
    for (const char* key : sr::kKeys) after[key] = 1;
    CHECK(sr::setup(after) == sr::setup(before));
    after["speed_mps"] = 6.0;
    CHECK(sr::setup(after) != sr::setup(before));
    // A study solved elsewhere while it is open here brings its own headline and warnings.
    CHECK(!sr::keepsOwn(false, "", ""));
    CHECK(!sr::keepsOwn(false, "Drag 0.3 N", "Drag 0.3 N"));
    CHECK(sr::keepsOwn(true, "Drag 0.3 N", "Drag 0.3 N"));
    CHECK(sr::keepsOwn(false, "Run failed: no answer", "Drag 0.3 N"));
    sr::setWarnings(flow, "Run failed: no answer", coarse, notes);
    CHECK(flow == json({{"type", "flow"}}));
    // Only a result that says it is a guide is marked as one: a stated error and neutral notes
    // are not a caution, an unchecked drag, a warning or a limiting note is.
    const std::vector<std::string> neutral{
        "Expected drag error about 12%, from comparisons with experiment and published solutions.",
        "10 cells of 1.41 mm across the part's 14.1 mm width, coarser away from it; air",
        "Model error: Cd +/- 0.05, 10 %; no compact shape compared with an experiment was further off."};
    CHECK(!sr::indicative("\xc2\xb1" "12%", {}, neutral));
    CHECK(!sr::indicative("", {}, {}));
    CHECK(sr::indicative("Unchecked", {}, neutral));
    CHECK(sr::indicative("\xc2\xb1" "12%", coarse, neutral));
    CHECK(sr::indicative("\xc2\xb1" "12%", {}, {neutral[0], "The boundary-layer mesh reached only 40 % of its "
                         "intended thickness, so skin friction and separation are less reliable."}));
    // A failed joint stands beside the parts' safety factor, once; a plain pass adds nothing.
    const std::string slips = "The bolted joint does not hold: the parts slip.";
    const json joints = {{"bolts", {{"verdict", "fail"}, {"headline", slips}, {"warnings", said}}},
                         {"welds", {{"verdict", "pass"}, {"headline", "The welds hold."}}}};
    std::vector<std::string> list = said;
    sr::addJoints(list, joints);
    sr::addJoints(list, joints);
    std::vector<std::string> expected = said;
    expected.push_back(slips);
    CHECK(list == expected);
    sr::addJoints(list, json());
    sr::addJoints(list, {{"bolts", json::array()}, {"welds", {{"warnings", 1}}}});
    CHECK(list == expected);
    // A force stands beside its own error: a cube square to the flow, a small lift that is real,
    // one inside its error, one whose error is not known.
    CHECK(sr::likeZero(-1.359e-15, 9.8e-10) && sr::toError(-1.359e-15, 9.8e-10) == 0.0);
    CHECK(!std::signbit(sr::toError(-1.359e-15, 9.8e-10)));
    CHECK(!sr::likeZero(-2e-10, 5e-11) && std::fabs(sr::toError(-2.04e-10, 5e-11) + 2.04e-10) < 1e-16);
    CHECK(sr::likeZero(0.5, 0.9) && std::fabs(sr::toError(0.5123, 0.9) - 0.51) < 1e-12);
    CHECK(!sr::likeZero(0.0, -1.0) && sr::toError(0.5123, -1.0) == 0.5123);
    CHECK(std::fabs(sr::ratioError(2.0, 0.1, 4.0, 0.4) - 0.075) < 1e-12);
    CHECK(sr::ratioError(2.0, 0.1, 4.0, -1.0) == -1.0 && sr::ratioError(2.0, -1.0, 4.0, 0.4) == -1.0);
    CHECK(sr::notes(json(3)).empty() && sr::notes({{"solver_notes", 1}}).empty());
    CHECK(sr::warnings({{"warnings", "text"}}).empty() && sr::warnings(json(3)).empty());
    CHECK(sr::warnings({{"results", {{"warnings", 1}}}}).empty() && sr::warnings(json::object()).empty());
    return 0;
}
