// core/mechanical/design_calc.h — machine-design calculators for people and agents.
//
// One catalogue serves both: every calculator describes its own inputs (label, quantity,
// default, help, choices), so the app draws its form and the MCP tools print their help from
// the same rows, and every answer has the same report shape. See contracts/design_calc.md.
//
// Canonical units: mm, N, MPa, N*m, rpm, kW, hours, degrees C. An input may also be text with
// a unit ("1/4 in", "2 kip", "30 ft-lbf"); it is converted here, never guessed.
// PURE: no OCCT, no document. Equations are from open textbooks and cited per step.
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "mechanical/mechanical.h"  // MechError

namespace chudware {
namespace mechanical {

struct CalcField {
    std::string key;
    std::string label;
    std::string kind;      // number | integer | choice | material | bool | text
    std::string quantity;  // length | force | stress | torque | speed | power | time | temp_delta | ratio | ""
    json fallback;         // default; null = optional, or required when `required`
    std::string help;
    bool required = false;
    std::vector<std::pair<std::string, std::string>> choices;  // value, label
    bool advanced = false;
};

struct CalcMaterial;

// Validated, unit-converted inputs of one call.
class CalcInputs {
public:
    CalcInputs(const std::vector<CalcField>& fields, const json& raw);
    bool has(const char* key) const;
    double num(const char* key) const;
    double num(const char* key, double fallback) const { return has(key) ? num(key) : fallback; }
    int integer(const char* key) const { return static_cast<int>(num(key)); }
    bool flag(const char* key) const;
    std::string text(const char* key) const;
    CalcMaterial material(const char* key) const;
    const json& values() const { return values_; }

private:
    json values_ = json::object();
};

struct CalcMaterial {
    std::string key, name;
    double E = 0.0, nu = 0.3, yield = 0.0, ultimate = 0.0;
    double alpha = 0.0;  // 1/K, typical for the family; 0 when unknown
};
// A registry name, or {"yield_mpa", "ultimate_mpa"?, "E_mpa"?, "nu"?, "name"?} from a datasheet.
CalcMaterial calc_material(const json& material);

// The uniform answer. A check compares a demand with a capacity; its safety factor decides the
// verdict: any factor under 1 fails, any under the required one is marginal.
class CalcReport {
public:
    void step(const std::string& title, const std::string& equation, const std::string& numbers,
              double value, const std::string& unit, const std::string& source = "");
    void result(const char* key, const std::string& label, double value, const std::string& unit,
                const std::string& quantity, const std::string& note = "");
    void result_text(const char* key, const std::string& label, const std::string& value);
    // advisory: falling short is at worst "marginal" (another check carries the load instead).
    void check(const char* key, const std::string& name, double demand, double capacity,
               const std::string& unit, double required, const std::string& meaning,
               const std::string& fix, bool advisory = false);
    void assume(const std::string& s) { assumptions.push_back(s); }
    void warn(const std::string& s) { warnings.push_back(s); }
    void advise(const std::string& s) { advice.push_back(s); }
    std::string verdict() const;  // pass | marginal | fail | info
    // The check with the least margin over what it needs, or null.
    const json* governing() const;
    json finish(const std::string& calc, const CalcInputs& in, std::string headline) const;

    json steps = json::array(), results = json::array(), checks = json::array();
    json assumptions = json::array(), warnings = json::array(), advice = json::array();
    json data = json::object();
};

struct CalcDef {
    std::string id, title, group, summary, use_when;
    std::vector<CalcField> fields;
    std::function<json(const CalcInputs&)> run;
};

const std::vector<CalcDef>& calc_catalogue();
std::vector<CalcDef> fastener_calcs();
std::vector<CalcDef> machine_element_calcs();
std::vector<CalcDef> weld_calcs();

// Number with 4 significant digits, no exponent for ordinary magnitudes.
std::string fmt(double v, int significant = 4);
// "1 1/2 in" -> 38.1 for a length. Throws MechError naming the accepted units.
double parse_quantity(const std::string& text, const std::string& quantity, const std::string& key);

// {"calc", "inputs"} -> report; {"group"?, "calc"?} -> catalogue.
json design_calc(const json& params);
json design_calc_list(const json& params);

// Field builders shared by the two catalogues.
CalcField number_field(const char* key, const char* label, const char* quantity, json fallback,
                       const char* help, bool required = false, bool advanced = false);
CalcField integer_field(const char* key, const char* label, json fallback, const char* help,
                        bool required = false, bool advanced = false);
CalcField choice_field(const char* key, const char* label, const char* fallback,
                       std::vector<std::pair<std::string, std::string>> choices, const char* help,
                       bool advanced = false);
CalcField material_field(const char* key, const char* label, const char* fallback, const char* help);
CalcField bool_field(const char* key, const char* label, bool fallback, const char* help,
                     bool advanced = false);
CalcField safety_field(double fallback);

}  // namespace mechanical
}  // namespace chudware
