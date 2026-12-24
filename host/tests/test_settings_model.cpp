// The data rules behind every settings form: which fields a stored record gets, what an edit
// changes, and what happens to a value that is refused.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "ui/firmware/fw_checks.h"
#include "ui/settings_model.h"

using namespace ui::form;

namespace {

[[noreturn]] void fail(const char* expression, int line) {
    std::fprintf(stderr, "test_settings_model.cpp:%d: CHECK failed: %s\n", line, expression);
    std::exit(1);
}
#define CHECK(expression) ((expression) ? static_cast<void>(0) : fail(#expression, __LINE__))

const Setting* find(const std::vector<Setting>& list, const std::string& path) {
    for (const Setting& s : list)
        if (s.path == path) return &s;
    return nullptr;
}

json study() {
    return {
        {"id", "study_1"},
        {"type", "static"},
        {"mesh_order", 2},
        {"fixtures", json::array({{{"face", "left"}, {"_pick", {{"body", 1}, {"topo", 4}}}}})},
        {"loads", json::array({{{"type", "force"}, {"vec", {0.0, 0.0, -1.0}}, {"note", "bolt side"}}})},
        {"contact", {{"max_gap_mm", 0.5}}},
        {"metadata", {{"review", {{"owner", "agent"}, {"approved", false}}}}},
        {"wallTempC", 40},
        {"sample_times_s", {0.0, 0.1, 0.25}},
        {"notes", json::array({"first", "second"})},
        {"curve", {{1.0, 2.0}, {3.0, 4.0}}},
        {"nothing", nullptr},
        {"empty", json::array()},
    };
}

void words() {
    CHECK(labelFromKey("max_gap_mm") == "Max gap");
    CHECK(unitFromKey("max_gap_mm") == "mm");
    CHECK(labelFromKey("k_w_mk") == "K");
    CHECK(unitFromKey("k_w_mk") == "W/(m K)");
    CHECK(unitFromKey("yield_mpa") == "MPa");
    CHECK(labelFromKey("viscosity_cst") == "Viscosity");
    CHECK(unitFromKey("viscosity_cst") == "cSt");
    CHECK(labelFromKey("displacement_cc_rev") == "Displacement");
    CHECK(unitFromKey("displacement_cc_rev") == "cc/rev");
    CHECK(unitFromKey("volume_l") == "L");
    CHECK(unitFromKey("t_init_c") == "degC");
    CHECK(labelFromKey("wallTempC") == "Wall temp C");
    CHECK(unitFromKey("criterion").empty());
    CHECK(labelFromKey("_s") == "S");  // nothing but a suffix still gets a name
    CHECK(valueText(json{{"max_gap_mm", 0.5}, {"on", true}}) == "Max gap 0.5 mm, On On");
    CHECK(valueText(json{1, 2.5, "x"}) == "1, 2.5, x");
    CHECK(valueText(json(0.1)) == "0.1");
    CHECK(valueText(json()) == "Not set");
    CHECK(valueText(json::object()) == "None");
}

void readableRecords() {
    const json result = {
        {"ok", true},
        {"peak_mpa", 12.5},
        {"joints", json::array({{{"name", "hinge"}, {"force_n", {1.0, 2.0, 3.0}}}})},
        {"points", {{0.0, 1.0}, {2.0, 3.0}}},
        {"summary", {{"end_time_s", 2}}},
        {"warnings", json::array()},
    };
    CHECK(readableText(result) ==
          "Joints 1:\n  Force: 1, 2, 3 N\n  Name: hinge\nOk: On\nPeak: 12.5 MPa\n"
          "Points 1: 0, 1\nPoints 2: 2, 3\nSummary:\n  End time: 2 s\nWarnings: None\n");
    CHECK(readableText(json::object()).empty());
}

void messages() {
    const std::vector<Setting> known{number("/contact/max_gap_mm", "Largest gap", "mm")};
    CHECK(plainMessage("/contact/max_gap_mm must be positive.", known) == "Largest gap must be positive.");
    CHECK(plainMessage("/mesh_order must be 1 or 2.", known) == "Mesh order must be 1 or 2.");
    CHECK(plainMessage("bad /loads/0/vec value", known) == "Bad Load 1: vec value");
    CHECK(plainMessage("Speed is in m/s, 1 / 2.", known) == "Speed is in m/s, 1 / 2.");
}

void unknownKeys() {
    const json record = study();
    const std::vector<Setting> known{number("/contact/max_gap_mm", "Largest gap", "mm")};
    const auto rows = otherSettings(record, known,
                                    {"/id", "/type", "/mesh_order", "/fixtures", "/loads/*/type",
                                     "/loads/*/vec"});
    CHECK(!find(rows, "/id"));
    CHECK(!find(rows, "/contact/max_gap_mm"));     // described: never listed twice
    CHECK(!find(rows, "/fixtures/0/_pick/body"));  // internal data stays hidden
    CHECK(!find(rows, "/loads/0/vec"));

    const Setting* note = find(rows, "/loads/0/note");
    CHECK(note && note->group == "Load 1" && note->label == "Note" && note->kind == Kind::Text);
    const Setting* owner = find(rows, "/metadata/review/owner");
    CHECK(owner && owner->group == "Metadata" && owner->label == "Review: owner");
    CHECK(find(rows, "/metadata/review/approved")->kind == Kind::Toggle);
    CHECK(find(rows, "/wallTempC")->kind == Kind::Number);
    CHECK(find(rows, "/wallTempC")->group == "Other settings");
    const Setting* times = find(rows, "/sample_times_s");
    CHECK(times && times->kind == Kind::NumberList && times->unit == "s");
    CHECK(find(rows, "/notes/1")->label == "Note 2");
    CHECK(find(rows, "/curve")->kind == Kind::Table && find(rows, "/curve")->columns.size() == 2);
    CHECK(find(rows, "/nothing")->kind == Kind::Readout);
    CHECK(find(rows, "/empty")->kind == Kind::Readout);
    CHECK(rows.front().group == "Other settings");

    // A key with JSON-pointer characters is still one field that edits the right value.
    const json odd = {{"a/b~c", 1.0}};
    const auto oddRows = otherSettings(odd, {}, {});
    CHECK(oddRows.size() == 1 && valueAt(odd, oddRows[0].path) == 1.0);
    CHECK(withValue(odd, oddRows[0], 2.0) == json({{"a/b~c", 2.0}}));
}

// Every stored value is reachable: described, listed, or deliberately covered.
void nothingIsLost() {
    const json record = study();
    const auto rows = otherSettings(record, {}, {});
    const json flat = record.flatten();
    for (auto it = flat.begin(); it != flat.end(); ++it) {
        bool shown = false;
        for (const Setting& s : rows) shown |= pathMatches(s.path, it.key());
        CHECK(shown);
    }
}

void oneEditChangesOneValue() {
    const json record = study();
    const Setting gap = number("/contact/max_gap_mm", "Largest gap", "mm").above(0.0);
    json expected = record;
    expected["contact"]["max_gap_mm"] = 0.75;
    CHECK(withValue(record, gap, 0.75) == expected);

    // Clearing removes the key only, and the block when the setting asks for that.
    json cleared = record;
    cleared["contact"] = json::object();
    CHECK(withValue(record, gap, json()) == cleared);
    Setting pruned = gap;
    pruned.prune();
    cleared.erase("contact");
    CHECK(withValue(record, pruned, json()) == cleared);

    // A new block starts from its seed; clearing something never stored adds nothing.
    const Setting frames = numberList("/transient/frame_times_s", "Times", "s")
                               .startingFrom({{"t_end_s", 60.0}});
    const json with = withValue(record, frames, json{0.0, 1.0});
    CHECK(with["transient"] == json({{"t_end_s", 60.0}, {"frame_times_s", {0.0, 1.0}}}));
    CHECK(withValue(record, frames, json()) == record);

    // List entries are edited in place; an entry that is gone changes nothing.
    CHECK(withValue(record, text("/notes/1", "Note"), "third")["notes"] == json({"first", "third"}));
    CHECK(withValue(record, text("/notes/9", "Note"), "x") == record);
}

void validation() {
    const json record = study();
    std::string error;
    json v = 0.0;
    const Setting gap = number("/contact/max_gap_mm", "Largest gap", "mm").above(0.0);
    CHECK(!checkValue(gap, record, v, error) && error == "Must be more than 0 mm.");
    v = -1.0;
    CHECK(!checkValue(number("/x", "X", "mm").atLeast(0.0), record, v, error) &&
          error == "Must be at least 0 mm.");
    v = 501;
    CHECK(!checkValue(integer("/contact/max_iterations", "Passes").range(1, 500), record, v, error) &&
          error == "Must be at most 500.");
    v = 2.5;
    CHECK(!checkValue(integer("/n", "N"), record, v, error));
    v = json();
    CHECK(checkValue(gap, record, v, error));
    CHECK(!checkValue(Setting(gap).required(), record, v, error));
    v = std::nan("");
    CHECK(!checkValue(gap, record, v, error));

    // A stored whole number stays whole; a fraction is still accepted.
    v = 45.0;
    CHECK(checkValue(number("/wallTempC", "Wall"), record, v, error) && v.is_number_integer());
    v = 45.5;
    CHECK(checkValue(number("/wallTempC", "Wall"), record, v, error) && v == 45.5);

    const Setting times = numberList("/sample_times_s", "Times", "s").atLeast(0.0);
    v = json::array({0.0, 0.5, 1.0});
    CHECK(checkValue(times, record, v, error) && v == json({0.0, 0.5, 1.0}));
    v = json::array({0.0, nullptr});
    CHECK(!checkValue(times, record, v, error));
    v = json::array({0.0, -1.0});
    CHECK(!checkValue(times, record, v, error));
    v = json::array();
    CHECK(checkValue(times, record, v, error) && v.is_null());
    v = json::array();
    CHECK(!checkValue(Setting(times).required(), record, v, error));
    v = json::array({1.0, 2.5, 4.0});  // whole numbers stay whole where one was stored
    CHECK(checkValue(numberList("", "List"), json::array({1, 2}), v, error) && v[0].is_number_integer() &&
          v[1] == 2.5 && v[2].is_number_integer());

    const Setting pairs = [] {
        Setting s = table("/interfaces/bonded", "Joined bodies", {"Body", "Body"}).atLeast(1);
        s.wholeNumbers = true;
        return s;
    }();
    v = json::array({json::array({1.0, 2.0})});
    CHECK(checkValue(pairs, record, v, error) && v[0][1].is_number_integer());
    v = json::array({json::array({1.0, 2.5})});
    CHECK(!checkValue(pairs, record, v, error));
    v = json::array({json::array({1.0})});
    CHECK(!checkValue(pairs, record, v, error));

    const Setting friction = [] {  // two bodies, then a value of its own
        Setting s = table("/contact/friction_pairs", "Friction", {"Body", "Body", "Friction"}).range(0.0, 2.0);
        s.wholeNumbers = s.valueLast = true;
        return s;
    }();
    v = json::array({json::array({1.0, 7.0, 0.15})});
    CHECK(checkValue(friction, record, v, error) && v == json::array({json::array({1, 7, 0.15})}) &&
          v[0][1].is_number_integer());
    for (const json& bad : {json::array({1.0, 2.5, 0.1}), json::array({0.0, 2.0, 0.1}),
                            json::array({1.0, 2.0, 2.5}), json::array({1.0, 2.0, -0.1})}) {
        v = json::array({bad});
        CHECK(!checkValue(friction, record, v, error));
    }

    const Setting mode = choice("/interfaces/default", "Touching bodies",
                                {{json(), "Automatic"}, {"free", "Free"}});
    v = "glued";
    CHECK(!checkValue(mode, record, v, error));
    v = "free";
    CHECK(checkValue(mode, record, v, error));
}

void draftsAndConflicts() {
    json record = study();
    int saves = 0;
    const Save save = [&](const json& candidate, std::string& error) {
        if (candidate["contact"].value("max_gap_mm", 0.0) == 13.0) {
            error = "/contact/max_gap_mm is unlucky.";
            return false;
        }
        ++saves;
        record = candidate;
        return true;
    };
    const Setting gap = number("/contact/max_gap_mm", "Largest gap", "mm").above(0.0);
    const std::vector<Setting> all{gap};
    Drafts drafts;

    // Refused by the form: nothing saved, the entry and its reason stay.
    const json before = record;
    CHECK(!commit(drafts, record, gap, -2.0, all, save));
    CHECK(record == before && saves == 0);
    CHECK(drafts.byPath.at(gap.path).value == -2.0);
    CHECK(issue(drafts, record, gap) == "Must be more than 0 mm.");

    // Something else in the record changes: the draft is untouched and can still be corrected.
    record["loads"].push_back({{"type", "pressure"}, {"magnitude", 1.0}});
    CHECK(issue(drafts, record, gap) == "Must be more than 0 mm.");

    // Refused by the engine: its message in plain words.
    CHECK(!commit(drafts, record, gap, 13.0, all, save));
    CHECK(issue(drafts, record, gap) == "Largest gap is unlucky.");

    // The same setting changes elsewhere: the draft must not overwrite it.
    record["contact"]["max_gap_mm"] = 0.9;
    CHECK(!commit(drafts, record, gap, 0.6, all, save));
    CHECK(record["contact"]["max_gap_mm"] == 0.9 && saves == 0);
    CHECK(issue(drafts, record, gap).find("changed to 0.9") != std::string::npos);
    CHECK(drafts.byPath.at(gap.path).value == 0.6);

    // Undone, then saved: everything nobody touched is still there.
    drafts.clear();
    json expected = record;
    expected["contact"]["max_gap_mm"] = 0.6;
    CHECK(commit(drafts, record, gap, 0.6, all, save));
    CHECK(record == expected && drafts.byPath.empty() && saves == 1);
    CHECK(!commit(drafts, record, gap, 0.6, all, save) && saves == 1);  // no change, no save
}

void blockChoicesShowWhatIsInside() {
    const json record = {{"schedule", {{"duty", 0.5}, {"agent_note", "keep"}}}};
    const std::vector<Setting> all{
        choice("/schedule", "Pattern", {{json(), "Constant"}, {json{{"duty", 0.5}}, "On and off", nullptr, "duty"}}),
        number("/schedule/duty", "Share")};
    const auto others = otherSettings(record, all, {});
    CHECK(others.size() == 1 && others[0].path == "/schedule/agent_note");
}

void waitingEdits() {
    json record = study();
    bool busy = true;
    const Save save = [&](const json& candidate, std::string& error) {
        if (busy) { error = "Wait for the engine."; return false; }
        record = candidate;
        return true;
    };
    const Setting gap = number("/contact/max_gap_mm", "Largest gap", "mm").above(0.0);
    const std::vector<Setting> all{gap};
    Drafts drafts;
    CHECK(!commit(drafts, record, gap, 0.7, all, save));
    CHECK(!retry(drafts, record, all, "Another reason.", save));
    busy = false;
    CHECK(retry(drafts, record, all, "Wait for the engine.", save));
    CHECK(record["contact"]["max_gap_mm"] == 0.7 && drafts.byPath.empty());
    CHECK(!retry(drafts, record, all, "Wait for the engine.", save));
}

void bodyMaterials() {
    const json steel = {{"E_mpa", 210000.0}, {"nu", 0.3}};
    const json split = withBodyMaterial(steel, 2);
    CHECK(split == json({{"default", steel}, {"per_body", {{"2", steel}}}}));
    json edited = split;
    edited["per_body"]["2"]["E_mpa"] = 70000.0;
    CHECK(withBodyMaterial(edited, 3)["per_body"]["2"]["E_mpa"] == 70000.0);
    CHECK(withoutBodyMaterial(withBodyMaterial(edited, 3), "3") == edited);
    CHECK(withoutBodyMaterial(edited, "2") == steel);
}

// A record cut off by a size limit still reads as rows; plain text stays as it is.
void cutRecords() {
    CHECK(inlineText(json("top face")) == "top face");
    CHECK(inlineText(json(4)) == "4");
    CHECK(inlineText(json()).empty());
    CHECK(inlineText(json{1, 2}) == "1, 2");
    CHECK(readableJson("just text") == "just text");
    CHECK(readableJson("{\"mesh_order\":2}") == "Mesh order: 2");
    const std::string cut = readableJson("{\"mesh_order\":2,\"loads\":[{\"note\":\"a [b\"},{\"no");
    CHECK(cut.find("Mesh order: 2") != std::string::npos);
    CHECK(cut.find("a [b") != std::string::npos);
    CHECK(cut.find('{') == std::string::npos && cut.find('"') == std::string::npos);
}

// Entries are added and removed as a whole, and a list covers only itself.
void lists() {
    const Setting nozzles = list("/nozzles", "Nozzles", "nozzle", {{"d_mm", 50.0}});
    const std::vector<Setting> all{nozzles, number("/nozzles/0/d_mm", "Bore", "mm")};
    json record = {{"nozzles", json::array({{{"d_mm", 50.0}, {"odd_key", 7}}})}};
    const auto save = [&](const json& candidate, std::string&) { record = candidate; return true; };
    const auto rest = otherSettings(record, all, {});
    CHECK(find(rest, "/nozzles/0/odd_key") && !find(rest, "/nozzles/0/d_mm"));
    Drafts drafts;
    json grown = record["nozzles"];
    grown.push_back(nozzles.newEntry);
    CHECK(commit(drafts, record, nozzles, grown, all, save));
    CHECK(record["nozzles"].size() == 2 && record["nozzles"][0]["odd_key"] == 7);
}

void firmwareChecks() {
    using namespace ui::firmware;
    const auto both = [](const json& check, const char* text, const char* sentence) {
        CHECK(fwCheckText(check) == text);
        CHECK(fwCheckSentence(text) == sentence);
        CHECK(fwCheckProblem(check).empty());
    };
    both(fwNewCheck(), "uart:hello", "Serial text \"hello\"");
    both({{"kind", "uart_within"}, {"text", "a@b; c"}, {"time_ms", 0.5}}, "uart_within:a@b; c@0.5ms",
         "Serial text \"a@b; c\" within 0.5 ms");
    both({{"kind", "gpio"}}, "gpio:PA5=1", "PA5 high at the end");
    both({{"kind", "gpio"}, {"pin", "PC13"}, {"level", 0}, {"when", "after"}, {"time_ms", 10}},
         "gpio:PC13=0@>10ms", "PC13 low after 10 ms");
    both({{"kind", "gpio"}, {"when", "before"}}, "gpio:PA5=1@<100ms", "PA5 high before 100 ms");
    both({{"kind", "gpio"}, {"when", "at"}}, "gpio:PA5=1@100ms", "PA5 high from 100 ms");
    both({{"kind", "toggles"}, {"compare", "=="}, {"count", 4}}, "toggles:PA5==4", "PA5 changes exactly 4 times");
    both({{"kind", "period"}, {"period_ms", 20}, {"tolerance_ms", 0.25}}, "period:PA5=20ms+-0.25ms",
         "PA5 period 20 ms, give or take 0.25 ms");
    CHECK(fwCheckText({{"kind", "gpio"}, {"when", "after"}, {"time_ms", 2000000}}) == "gpio:PA5=1@>2000000ms");
    CHECK(!fwCheckProblem({{"kind", "gpio"}, {"pin", "PA16"}}).empty());
    CHECK(!fwCheckProblem({{"kind", "uart"}, {"text", " "}}).empty());
    CHECK(fwCheckSentence("something new") == "something new");
    const json record = {{"checks", json::array({{{"kind", "gpio"}}, {{"kind", "toggles"}}})}};
    const auto fields = fwCheckSettings(record);
    CHECK(find(fields, "/checks/0/when") && !find(fields, "/checks/0/time_ms"));
    CHECK(find(fields, "/checks/1/count") && !find(fields, "/checks/1/text"));
}

}  // namespace

int main() {
    words();
    readableRecords();
    messages();
    unknownKeys();
    nothingIsLost();
    oneEditChangesOneValue();
    validation();
    draftsAndConflicts();
    blockChoicesShowWhatIsInside();
    waitingEdits();
    bodyMaterials();
    cutRecords();
    lists();
    firmwareChecks();
    std::puts("test_settings_model: ok");
    return 0;
}
