#pragma once
// settings_model.h — what a settings form shows for a stored record, and how one edit changes it.
//
// Panels keep their settings as nested JSON records that agents write too. This model turns such a
// record into plain fields: the settings a panel knows (label, unit, help, choices, limits) and,
// for keys nobody described, a field whose label and unit come from the key itself. An edit
// replaces exactly one value, so everything else in the record survives untouched.
//
// No ImGui here; settings_form.h draws these fields with the kit.

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace ui {
namespace form {

using json = nlohmann::json;

enum class Kind {
    Number,
    Integer,
    Toggle,
    Choice,
    Text,
    Vector,      // three numbers, X / Y / Z
    NumberList,  // any count of numbers, typed as "0, 0.1, 0.2"
    Table,       // rows of numbers with named columns; rows can be added and removed
    List,        // entries added and removed here; each one's values are settings of their own
    Readout,     // shown, not editable (an empty list, nothing stored)
};

struct Choice {
    json value;             // stored value; null = leave unset
    std::string label;
    const char* help = nullptr;
    // For a choice between whole blocks: selected when the stored object has this key.
    const char* key = nullptr;
};

// One setting. `path` is a JSON pointer into the record.
struct Setting {
    std::string path;
    std::string group;
    std::string label;
    std::string unit;       // any spelling kit::unitText() knows ("mm", "MPa", "W/(m K)")
    std::string help;
    std::string warning;    // under the field: what is wrong with the value it holds ("" = nothing)
    Kind kind = Kind::Text;
    bool optional = true;   // may be unset: clearing the field removes the key
    json fallback;          // the value in use while unset
    std::string hint;       // shown in the empty field; defaults to `fallback`
    double minV = -1.0e300, maxV = 1.0e300;
    bool aboveMin = false;  // minV itself is not allowed
    std::vector<Choice> choices;       // Choice; Table: a menu in every cell instead of a number
    std::vector<std::string> columns;  // Table: "Frequency (Hz)"
    bool wholeNumbers = false;         // Table: body numbers and other counts
    bool valueLast = false;            // Table: `choices`, whole numbers from 1 and the like are
                                       // for the first columns; the last is a number in the range
    std::string entryName;  // List: what one entry is called ("Nozzle")
    json newEntry;          // List: what an added entry starts as
    json seed;              // a missing parent block starts as this before the value is set
    bool pruneEmpty = false;  // clearing the last value of the parent block removes the block

    Setting& in(std::string g) { group = std::move(g); return *this; }
    Setting& tip(std::string t) { help = std::move(t); return *this; }
    Setting& usually(json v) { fallback = std::move(v); return *this; }
    Setting& empty(std::string h) { hint = std::move(h); return *this; }
    Setting& required() { optional = false; return *this; }
    Setting& range(double lo, double hi) { minV = lo; maxV = hi; return *this; }
    Setting& atLeast(double lo) { minV = lo; return *this; }
    Setting& atMost(double hi) { maxV = hi; return *this; }
    Setting& above(double lo) { minV = lo; aboveMin = true; return *this; }
    Setting& startingFrom(json block) { seed = std::move(block); return *this; }
    Setting& prune() { pruneEmpty = true; return *this; }
};

Setting number(std::string path, std::string label, std::string unit = {});
Setting integer(std::string path, std::string label, std::string unit = {});
Setting toggle(std::string path, std::string label, bool whenUnset = false);
Setting choice(std::string path, std::string label, std::vector<Choice> choices);
Setting text(std::string path, std::string label);
Setting vector3(std::string path, std::string label, std::string unit = {});
Setting numberList(std::string path, std::string label, std::string unit = {});
Setting table(std::string path, std::string label, std::vector<std::string> columns);
Setting list(std::string path, std::string label, std::string entryName, json newEntry);

// ---- words from keys -------------------------------------------------------------------------
// "max_gap_mm" -> "Max gap", "nozzleTempC" -> "Nozzle temp C".
std::string labelFromKey(const std::string& key);
// "max_gap_mm" -> "mm", "k_w_mk" -> "W/(m K)"; "" when the key names no unit.
std::string unitFromKey(const std::string& key);
// A stored value as words: "On", "1, 2, 3", "Not set". Never braces or quotes.
std::string valueText(const json& value);
// A whole record as an indented list of "Label: value unit" lines, to read or paste somewhere.
std::string readableText(const json& record);
// One value within a sentence or a row: text and numbers as they are, lists and blocks in words.
std::string inlineText(const json& value);
// Text that may hold a record (tool arguments): the record as readableText, also when it was cut
// off somewhere; anything else unchanged.
std::string readableJson(const std::string& text);
// An engine or validation message with every "/contact/max_gap_mm" replaced by the field's label.
std::string plainMessage(const std::string& message, const std::vector<Setting>& settings);

// ---- reading ---------------------------------------------------------------------------------
json valueAt(const json& record, const std::string& path);  // null when absent
// Fields for every stored value that `settings` and `covered` leave out, grouped by the block it
// is in ("Other settings" at the top level). `covered` lists what is shown elsewhere or is not a
// setting: a pointer whose segments may be "*", covering everything below it.
std::vector<Setting> otherSettings(const json& record, const std::vector<Setting>& settings,
                                   const std::vector<std::string>& covered);
bool pathMatches(const std::string& pattern, const std::string& path);

// ---- editing ---------------------------------------------------------------------------------
// Checks one value and brings it into stored form (a typed list becomes numbers, 5.0 stays the
// whole number 5 where one was stored). False with a sentence for the person at the field.
bool checkValue(const Setting& setting, const json& record, json& value, std::string& error);
// The record with that one setting changed; a null value unsets it.
json withValue(const json& record, const Setting& setting, const json& value);

// Edits that were refused stay in their fields until they are corrected or undone.
struct Draft {
    json value;         // what the person entered
    json base;          // the stored value they started from
    std::string error;
};
struct Drafts {
    std::map<std::string, Draft> byPath;
    void clear() { byPath.clear(); }
};
// Saves a whole candidate record, or refuses it with a reason.
using Save = std::function<bool(const json& candidate, std::string& error)>;

// Applies one edit. A refused value becomes a draft with its reason and the record is unchanged.
// A draft is never written over a value that something else changed in the meantime.
bool commit(Drafts& drafts, const json& record, const Setting& setting, json value,
            const std::vector<Setting>& settings, const Save& save);
// Applies the drafts that were refused for `reason` again, once that reason has passed.
bool retry(Drafts& drafts, const json& record, const std::vector<Setting>& settings,
           const std::string& reason, const Save& save);
// The message for a field: why its draft was refused, or that the setting changed since.
std::string issue(const Drafts& drafts, const json& record, const Setting& setting);

// ---- materials per body ----------------------------------------------------------------------
// material {E_mpa, ...} <-> material {default: {...}, per_body: {"1": {...}}}.
json withBodyMaterial(const json& material, int body);
json withoutBodyMaterial(const json& material, const std::string& body);

}  // namespace form
}  // namespace ui
