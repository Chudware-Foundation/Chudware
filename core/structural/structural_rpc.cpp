// Structural RPC dispatch — see structural_rpc.h.

#include "structural/structural_rpc.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <sstream>
#include <set>
#include <stdexcept>
#include <utility>

#include "structural/checks.h"
#include "structural/estimate.h"
#include "structural/model.h"
#include "structural/sections.h"
#include "structural/solver.h"
#include "structural/wood.h"

namespace chudware::structural {
namespace {

nlohmann::json err_env(const std::string& code, const std::string& message,
                       const std::string& detail = "") {
    return {{"code", code}, {"message", message}, {"detail", detail}};
}

// Resolve the structure document from params: inline "doc" object wins, else
// "doc_path" is read from disk (mirrors structural_tools._load_structure).
nlohmann::json doc_json_from_params(const nlohmann::json& params) {
    if (params.contains("doc") && params["doc"].is_object()) return params["doc"];
    const std::string path = params.value("doc_path", "");
    if (path.empty()) {
        throw std::invalid_argument("struct_* requires a 'doc' object or a 'doc_path'");
    }
    std::ifstream fh(path);
    if (!fh) {
        throw std::runtime_error("document not found: " + path);
    }
    std::stringstream ss;
    ss << fh.rdbuf();
    return nlohmann::json::parse(ss.str());
}

// load_combo param: a combo name (default DEAD_LIVE) or a list of names —
// mirrors analysis.analyze_doc's str|list acceptance.
std::vector<LoadCombo> combos_from_params(const nlohmann::json& params) {
    std::vector<LoadCombo> combos;
    std::set<std::string> seen;
    const nlohmann::json lc = params.contains("load_combo") ? params["load_combo"]
                                                            : nlohmann::json("DEAD_LIVE");
    auto add_combo = [&](const nlohmann::json& name) {
        if (!name.is_string()) throw std::invalid_argument("load_combo names must be strings");
        const LoadCombo combo = get_combo(name.get<std::string>());
        if (!seen.insert(combo.name).second) {
            throw std::invalid_argument("duplicate load_combo '" + combo.name + "'");
        }
        combos.push_back(combo);
    };
    if (lc.is_array()) {
        if (lc.empty()) throw std::invalid_argument("load_combo list must not be empty");
        for (const nlohmann::json& name : lc) add_combo(name);
    } else {
        add_combo(lc);
    }
    return combos;
}

const char* kSelfWeightNote =
    "Self weight is not added: set self_weight true in a dead load case.";
const char* kSelfWeightAddedNote =
    "Self weight is added where a load case asks for it. It covers the members only, not floors, "
    "cladding or connections.";

bool self_weight_included(const StructureDoc& doc) {
    return std::any_of(doc.load_cases.begin(), doc.load_cases.end(), [](const nlohmann::json& lc) {
        return lc.value("self_weight", false) && !lc.contains("element_ids") &&
               lc.value("factor", 1.0) > 0.0;
    });
}

bool has_load(const nlohmann::json& lc) {
    const double w = lc.contains("distributed") ? lc["distributed"].value("w_n_per_mm", 0.0) : 0.0;
    const double p = lc.contains("point") ? lc["point"].value("p_n", 0.0) : 0.0;
    return (w != 0.0 || p != 0.0 || lc.value("self_weight", false)) &&
           lc.value("factor", 1.0) != 0.0;
}

// Load cases with a nonzero load whose kind has no factor in any combination.
nlohmann::json loads_not_included(const StructureDoc& doc, const std::vector<LoadCombo>& combos) {
    std::set<std::string> covered;
    for (const LoadCombo& combo : combos) {
        for (const auto& factor : combo.factors()) covered.insert(factor.first);
    }
    nlohmann::json out = nlohmann::json::array();
    for (const nlohmann::json& lc : doc.load_cases) {
        const std::string kind = load_case_kind(lc);
        if (covered.count(kind) || !has_load(lc)) continue;
        out.push_back({{"id", lc.value("id", nlohmann::json(nullptr))},
                       {"label", lc.value("label", nlohmann::json(nullptr))},
                       {"kind", kind}});
    }
    return out;
}

std::string join(const nlohmann::json& items) {
    std::string out;
    for (const nlohmann::json& item : items) {
        if (!out.empty()) out += "; ";
        out += item.get<std::string>();
    }
    return out;
}

nlohmann::json rpc_analyze(const nlohmann::json& params) {
    const StructureDoc doc = structure_doc_from_dict(doc_json_from_params(params));
    const std::vector<LoadCombo> combos = combos_from_params(params);
    std::vector<ReactionRow> reaction_rows;
    AnalysisOptions options;
    options.second_order = params.value("second_order", false);
    const std::vector<AnalysisRow> rows = analyze_doc(doc, combos, &reaction_rows, options);
    nlohmann::json results = nlohmann::json::array();
    for (const AnalysisRow& row : rows) results.push_back(row.to_dict());
    nlohmann::json reactions = nlohmann::json::array();
    for (const ReactionRow& reaction : reaction_rows) reactions.push_back(reaction.to_dict());
    return {{"load_combo", params.value("load_combo", nlohmann::json("DEAD_LIVE"))},
            {"units", {{"force", "N"}, {"moment", "N*mm"}, {"displacement", "mm"}}},
            {"loads_not_included", loads_not_included(doc, combos)},
            {"self_weight_included", self_weight_included(doc)},
            {"second_order", options.second_order},
            {"limitations",
             {self_weight_included(doc) ? kSelfWeightAddedNote : kSelfWeightNote,
              options.second_order
                  ? "Second-order elastic analysis on the displaced joints. A member's own bowing "
                    "is only partly covered: split it into several elements to capture it. No "
                    "imperfections, yielding or shear deformation."
                  : "First-order elastic analysis: no buckling, no second-order effects and no "
                    "shear deformation."}},
            {"results", std::move(results)},
            {"reactions", std::move(reactions)}};
}

// Strength properties in the same local major/minor axes the frame solver uses:
// Sx pairs with moment_z, Sy with moment_y.
nlohmann::json section_for(const StructuralElement& el, const AnalysisRow& row,
                           const BracedLengths& braced) {
    const SectionProps p = section_properties(el.section_name, el.material, el.element_type);
    return {{"A", p.A},
            {"Sx", p.S_major},
            {"Sy", p.S_minor},
            {"Ix", p.Iz},
            {"Iy", p.Iy},
            {"J", p.J},
            {"Zx", p.Z_major},
            {"Zy", p.Z_minor},
            {"Cw", p.Cw},
            {"shape", p.shape},
            {"d", p.d},
            {"bf", p.bf},
            {"tw", p.tw},
            {"tf", p.tf},
            {"length_major_mm", braced.major_mm},
            {"length_minor_mm", braced.minor_mm},
            {"beam_length_mm",
             el.unbraced_length_mm > 0.0 ? el.unbraced_length_mm : braced.flange_mm},
            {"shear_length_mm", el.length_mm},
            {"ends_laterally_supported", row.ends_laterally_supported}};
}

// Downward direction (first dead load case with a direction) and the two level
// directions square to it, each both ways, for the sideways loads of AISC C2.2b.
std::vector<AnalysisOptions> stability_analyses(const StructureDoc& doc) {
    std::array<double, 3> down = {0.0, 0.0, -1.0};
    for (const nlohmann::json& lc : doc.load_cases) {
        if (load_case_kind(lc) == "dead" && lc.contains("gravity")) {
            down = lc["gravity"].get<std::array<double, 3>>();
            break;
        }
    }
    auto unit = [](std::array<double, 3> v) {
        const double n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        for (double& x : v) x /= n;
        return v;
    };
    auto cross = [](const std::array<double, 3>& a, const std::array<double, 3>& b) {
        return std::array<double, 3>{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
                                     a[0] * b[1] - a[1] * b[0]};
    };
    down = unit(down);
    const std::array<double, 3> other = std::abs(down[1]) < 0.9 ? std::array<double, 3>{0, 1, 0}
                                                                : std::array<double, 3>{0, 0, 1};
    const std::array<double, 3> first = unit(cross(other, down)), second = cross(down, first);
    std::vector<AnalysisOptions> out;
    for (const auto& direction : {first, second}) {
        for (double sign : {1.0, -1.0}) {
            AnalysisOptions options;
            options.second_order = options.design_stiffness = true;
            options.down = down;
            for (int k = 0; k < 3; ++k) options.sway[k] = sign * direction[k];
            out.push_back(options);
        }
    }
    return out;
}

// A member of a frame that buckles as a whole: at least that ratio, or its own if worse.
nlohmann::json buckled_row(CheckResult r, double load_factor) {
    const double ratio = 1.0 / std::clamp(load_factor, 1e-9, 1.0);
    if (ratio > r.dc_ratio) {
        r.dc_buckling = r.dc_strength = r.dc_ratio = ratio;
        r.governing_limit = "frame_buckling";
    }
    r.passed = false;
    return r.to_dict();
}

nlohmann::json unavailable_row(const AnalysisRow& row, const std::string& reason) {
    return {{"element_id", row.element_id},
            {"combo", row.combo},
            {"dc_ratio", nullptr},
            {"passed", false},
            {"governing_limit", "check_unavailable"},
            {"dc_axial", nullptr},
            {"dc_bending", nullptr},
            {"dc_deflection", nullptr},
            {"status", "unavailable"},
            {"missing_checks", {"every strength check"}},
            {"reason", reason},
            {"disclaimer", kCheckDisclaimer}};
}

nlohmann::json rpc_check(const nlohmann::json& params) {
    const StructureDoc doc = structure_doc_from_dict(doc_json_from_params(params));
    std::set<std::string> kinds;
    for (const nlohmann::json& lc : doc.load_cases) {
        const std::string kind = load_case_kind(lc);
        if (has_load(lc)) kinds.insert(kind);
    }
    // Every combination the loads call for is checked, whatever was asked for: strength
    // combinations for steel, allowable-stress ones for wood.
    std::vector<LoadCombo> strength, allowable;
    auto add = [&kinds](std::vector<LoadCombo>& list, LoadCombo combo) {
        if (!kinds.count("dead")) combo.dead = 0.0;
        if (!kinds.count("live")) combo.live = 0.0;
        if (!kinds.count("wind")) combo.wind = 0.0;
        if (!kinds.count("snow")) combo.snow = 0.0;
        if (combo.factors().empty()) return;
        for (const LoadCombo& seen : list) {
            if (seen.name == combo.name || seen.factors() == combo.factors()) return;
        }
        list.push_back(combo);
    };
    for (const LoadCombo& combo : combos_from_params(params)) {
        add(combo.name.rfind("ASD_", 0) == 0 ? allowable : strength, combo);
    }
    for (const LoadCombo& combo : strength_combos(kinds)) add(strength, combo);
    for (const LoadCombo& combo : allowable_stress_combos(kinds)) add(allowable, combo);
    bool any_wood = false, any_other = false, any_steel = false;
    for (const StructuralElement& el : doc.elements) {
        const bool wood = is_wood_material(el.material) && el.element_type != "footing";
        any_wood = any_wood || wood;
        any_other = any_other || !wood;
        any_steel = any_steel || steel_yield_mpa(el.material) > 0.0;
    }
    std::vector<LoadCombo> combos;
    if (any_other) combos = strength;
    const size_t strength_count = combos.size();
    if (any_wood) combos.insert(combos.end(), allowable.begin(), allowable.end());

    const std::vector<AnalysisRow> rows = analyze_doc(doc, combos);
    std::vector<LoadCombo> service_combos;
    service_combos.reserve(combos.size());
    for (const LoadCombo& combo : combos) {
        service_combos.push_back({combo.name,
                                  combo.dead != 0.0 ? 1.0 : 0.0,
                                  combo.live != 0.0 ? 1.0 : 0.0,
                                  combo.wind != 0.0 ? 1.0 : 0.0,
                                  combo.snow != 0.0 ? 1.0 : 0.0});
    }
    const std::vector<AnalysisRow> service_rows = analyze_doc(doc, service_combos);

    // Second-order design forces of steel frames, per combination and sway direction.
    const size_t n = doc.elements.size();
    std::vector<std::vector<std::vector<AnalysisRow>>> design(strength_count);
    std::vector<double> buckles_at(strength_count, 0.0);
    if (any_steel) {
        const std::vector<AnalysisOptions> runs = stability_analyses(doc);
        for (size_t c = 0; c < strength_count; ++c) {
            try {
                for (const AnalysisOptions& options : runs) {
                    design[c].push_back(analyze_doc(doc, {combos[c]}, nullptr, options));
                }
            } catch (const FrameInstability& e) {
                buckles_at[c] = std::max(e.load_factor, 1e-9);
            }
        }
    }

    // What braces a member depends on the forces it has to hold, so once per combination.
    const std::vector<MemberRun> runs = find_runs(doc);
    std::vector<std::vector<BracedLengths>> braced;
    for (size_t c = 0; c < combos.size(); ++c) {
        std::vector<AnalysisRow> demand(rows.begin() + c * n, rows.begin() + (c + 1) * n);
        for (size_t r = 0; c < strength_count && r < design[c].size(); ++r) {
            for (size_t i = 0; i < n; ++i) {
                const AnalysisRow& row = design[c][r][i];
                demand[i].axial_min_n = std::min(demand[i].axial_min_n, row.axial_min_n);
                demand[i].moment_z_nmm =
                    std::max(std::abs(demand[i].moment_z_nmm), std::abs(row.moment_z_nmm));
            }
        }
        braced.push_back(braced_lengths(runs, demand, c >= strength_count));
    }

    const nlohmann::json left_out = loads_not_included(doc, combos);
    nlohmann::json results = nlohmann::json::array();
    std::set<std::string> failed, incomplete;
    std::string first_failure, first_missing;
    double worst = 0.0;
    for (size_t index = 0; index < rows.size(); ++index) {
        const AnalysisRow& row = rows[index];
        const size_t c = index / n;
        const StructuralElement* el = &doc.elements[index % n];
        if (el->id != row.element_id) throw std::runtime_error("analysis rows are out of order");
        const bool wood = is_wood_material(el->material) && el->element_type != "footing";
        if (wood != (c >= strength_count)) continue;

        nlohmann::json checked;
        std::string unavailable;
        if (el->element_type == "footing") {
            unavailable = "footing capacity requires soil bearing and reinforced-concrete design inputs";
        } else if (el->element_type == "stud_wall") {
            unavailable = "a stud wall is not checked: its studs, plates and sheathing are not modelled";
        } else {
            try {
                const nlohmann::json section = section_for(*el, row, braced[c][index % n]);
                if (steel_yield_mpa(el->material) <= 0.0) {
                    checked = check_member(row.to_dict(), section, el->material,
                                           combos[c].load_duration).to_dict();
                } else if (buckles_at[c] > 0.0) {
                    nlohmann::json demand = row.to_dict();
                    demand["stability_analysed"] = true;
                    checked = buckled_row(check_member(demand, section, el->material), buckles_at[c]);
                } else {
                    for (const std::vector<AnalysisRow>& run : design[c]) {
                        nlohmann::json demand = run.at(index % n).to_dict();
                        demand["stability_analysed"] = true;
                        nlohmann::json one = check_member(demand, section, el->material).to_dict();
                        if (checked.is_null() || one["dc_ratio"] > checked["dc_ratio"]) {
                            std::swap(checked, one);
                        }
                    }
                }
            } catch (const std::invalid_argument& e) {
                unavailable = e.what();
            }
        }
        if (!unavailable.empty()) {
            incomplete.insert(row.element_id);
            if (first_missing.empty()) first_missing = row.element_id + ": " + unavailable;
            results.push_back(unavailable_row(row, unavailable));
            continue;
        }

        // Both runs list the same members in the same order.
        const double deflection_limit_mm = el->length_mm / 240.0;
        const AnalysisRow& service = service_rows.at(index);
        const double service_deflection_mm = std::max(
            std::hypot(service.deflection_y_mm, service.deflection_z_mm),
            service.deflection_from_chord_mm);
        const double dc_deflection = service_deflection_mm / deflection_limit_mm;
        checked["dc_deflection"] = dc_deflection;
        checked["service_deflection_mm"] = service_deflection_mm;
        checked["deflection_limit_mm"] = deflection_limit_mm;
        checked["deflection_limit_basis"] = "L/240 total-load preliminary";
        checked["deflection_load_basis"] =
            "unfactored service components corresponding to selected strength combo";
        if (dc_deflection > checked["dc_ratio"].get<double>()) {
            checked["dc_ratio"] = dc_deflection;
            checked["governing_limit"] = "deflection_L_over_240";
        }
        const double dc = checked["dc_ratio"].get<double>();
        const bool gaps = !checked["missing_checks"].empty();
        if (checked["dc_buckling"].get<double>() > 0.0) {
            checked["buckling_basis"] =
                "pinned ends (K = 1), worse axis; a joint shortens the column only in a direction "
                "in which a support or the rest of the structure holds it stiffly enough";
            checked["column_length_major_mm"] = braced[c][index % n].major_mm;
            checked["column_length_minor_mm"] = braced[c][index % n].minor_mm;
        }
        if (checked["dc_bending"].get<double>() > 0.0) {
            checked["bending_basis"] = el->unbraced_length_mm > 0.0
                ? "compression flange braced every unbraced_length_mm, as given in the document"
                : "compression flange braced only by supports and by members framing in sideways "
                  "that are held themselves; set unbraced_length_mm if something else, such as a "
                  "deck, holds it";
            checked["beam_unbraced_length_mm"] = el->unbraced_length_mm > 0.0
                ? el->unbraced_length_mm : braced[c][index % n].flange_mm;
        }
        if (gaps) {
            incomplete.insert(row.element_id);
            if (first_missing.empty()) {
                first_missing = row.element_id + ": " + join(checked["missing_checks"]);
            }
        }
        checked["passed"] = dc <= 1.0 && !gaps;
        if (dc > 1.0) {
            checked["status"] = "evaluated";
            failed.insert(row.element_id);
            if (dc > worst) {
                worst = dc;
                std::ostringstream text;
                text.precision(3);
                text << row.element_id << " is at " << dc << " times the limit ("
                     << checked["governing_limit"].get<std::string>() << ")";
                first_failure = text.str();
            }
            checked["reason"] = "Fails " + checked["governing_limit"].get<std::string>() + ".";
        } else if (gaps) {
            // No D/C ratio is given, so nothing downstream can read it as a pass.
            checked["status"] = "not_checked";
            checked["partial_dc_ratio"] = dc;
            checked["dc_ratio"] = nullptr;
            checked["reason"] = "Not a pass. Not checked: " + join(checked["missing_checks"]) + ".";
        } else {
            checked["status"] = "evaluated";
        }
        results.push_back(std::move(checked));
    }

    const bool complete = incomplete.empty();
    nlohmann::json combos_checked = nlohmann::json::array();
    for (const LoadCombo& combo : combos) combos_checked.push_back(combo.name);
    nlohmann::json limitations = {
        self_weight_included(doc) ? kSelfWeightAddedNote : kSelfWeightNote,
        "Loads act together and only in the direction given: wind from another side and live load "
        "on part of the structure each need their own run. Wind is the strength-level (ASCE 7-16) "
        "wind.",
        "The L/240 deflection limit uses each element's own length, so a span drawn in several "
        "pieces is judged more strictly.",
        "Never checked here: connections, net section at holes, bearing at supports, bases and "
        "foundations, seismic loads, and creep of wood under long-term load."};
    nlohmann::json out = {
        {"load_combo", params.value("load_combo", nlohmann::json("DEAD_LIVE"))},
        {"load_combos_checked", std::move(combos_checked)},
        {"units", {{"force", "N"}, {"moment", "N*mm"}, {"displacement", "mm"}}},
        {"complete", complete},
        {"passed", complete && failed.empty()},
        {"loads_not_included", left_out},
        {"self_weight_included", self_weight_included(doc)},
        {"method",
         {{"steel", "ANSI/AISC 360-16 LRFD; second-order analysis by the direct analysis method"},
          {"wood", "2018 NDS ASD; No. 2 grade, dry, normal temperature"},
          {"load_combinations", "ASCE 7-16 2.3.1 (steel) and 2.4.1 (wood)"}}},
        {"limitations", limitations}};
    out.update(nlohmann::json{
        {"disclaimer", kCheckDisclaimer},
        {"results", std::move(results)}});
    if (!failed.empty() || !complete) {
        std::string reason;
        if (!failed.empty()) {
            reason = std::to_string(failed.size()) + " member(s) fail; worst: " + first_failure + ".";
        }
        if (!complete) {
            if (!reason.empty()) reason += " ";
            reason += std::to_string(incomplete.size()) +
                      " member(s) are not fully checked; " + first_missing + ".";
        }
        out["reason"] = std::move(reason);
    }
    return out;
}

nlohmann::json rpc_estimate(const nlohmann::json& params) {
    const StructureDoc doc = structure_doc_from_dict(doc_json_from_params(params));
    const RateTable rates = load_rates(params.value("rates_path", ""));
    return estimate(doc, rates);
}

}  // namespace

bool call(const std::string& method, const nlohmann::json& params, nlohmann::json& result,
          std::string& err) {
    (void)err;  // reserved — expected failures ride inside `result` (see header)
    try {
        if (method == "struct_analyze") {
            result = rpc_analyze(params);
        } else if (method == "struct_check") {
            result = rpc_check(params);
        } else if (method == "struct_estimate") {
            result = rpc_estimate(params);
        } else {
            return false;
        }
        return true;
    } catch (const nlohmann::json::exception& e) {
        result = err_env("invalid_json", e.what());
        return true;
    } catch (const std::invalid_argument& e) {
        result = err_env("invalid_schema", e.what());
        return true;
    } catch (const std::out_of_range& e) {
        result = err_env("unknown_key", e.what());
        return true;
    } catch (const std::exception& e) {
        result = err_env("solver_error", e.what());
        return true;
    }
}

}  // namespace chudware::structural
