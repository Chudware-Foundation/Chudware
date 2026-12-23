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
    "Self weight is not added: include it in a dead load case.";

// Load cases with a nonzero load whose kind has no factor in any combination.
nlohmann::json loads_not_included(const StructureDoc& doc, const std::vector<LoadCombo>& combos) {
    std::set<std::string> covered;
    for (const LoadCombo& combo : combos) {
        for (const auto& factor : combo.factors()) covered.insert(factor.first);
    }
    nlohmann::json out = nlohmann::json::array();
    for (const nlohmann::json& lc : doc.load_cases) {
        const std::string kind = load_case_kind(lc);
        const double w = lc.contains("distributed")
                             ? lc["distributed"].value("w_n_per_mm", 0.0) : 0.0;
        const double p = lc.contains("point") ? lc["point"].value("p_n", 0.0) : 0.0;
        if (covered.count(kind) || (w == 0.0 && p == 0.0) || lc.value("factor", 1.0) == 0.0) continue;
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
    const std::vector<AnalysisRow> rows = analyze_doc(doc, combos, &reaction_rows);
    nlohmann::json results = nlohmann::json::array();
    for (const AnalysisRow& row : rows) results.push_back(row.to_dict());
    nlohmann::json reactions = nlohmann::json::array();
    for (const ReactionRow& reaction : reaction_rows) reactions.push_back(reaction.to_dict());
    return {{"load_combo", params.value("load_combo", nlohmann::json("DEAD_LIVE"))},
            {"units", {{"force", "N"}, {"moment", "N*mm"}, {"displacement", "mm"}}},
            {"loads_not_included", loads_not_included(doc, combos)},
            {"self_weight_included", false},
            {"limitations",
             {kSelfWeightNote,
              "First-order elastic analysis: no buckling, no second-order effects and no shear "
              "deformation."}},
            {"results", std::move(results)},
            {"reactions", std::move(reactions)}};
}

// Resolve strength properties in the same local major/minor axes used by the
// frame solver. Sx pairs with moment_z; Sy pairs with moment_y.
nlohmann::json section_for(const StructuralElement& el, bool ends_laterally_supported) {
    const SectionProps props =
        section_properties(el.section_name, el.material, el.element_type);
    nlohmann::json section = {{"A", props.A},
                              {"Sx", props.S_major},
                              {"Sy", props.S_minor},
                              {"Ix", props.Iz},
                              {"Iy", props.Iy},
                              {"E", props.E},
                              {"length_mm", el.length_mm},
                              {"ends_laterally_supported", ends_laterally_supported},
                              {"solid", props.solid}};
    const auto rolled = get_aisc_section(el.section_name);
    // Channels are left out: they can also buckle by twisting.
    const auto designation = el.section_name.find_last_of(':');
    const char shape = static_cast<char>(std::toupper(static_cast<unsigned char>(
        el.section_name[designation == std::string::npos ? 0 : designation + 1])));
    if (rolled && (shape == 'W' || shape == 'S')) {
        for (const char* key : {"d", "bf", "tf", "tw"}) section[key] = (*rolled)[key];
    }
    return section;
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
    std::vector<LoadCombo> combos = combos_from_params(params);
    std::set<std::string> kinds;
    for (const nlohmann::json& lc : doc.load_cases) kinds.insert(load_case_kind(lc));
    // 1.4D governs whenever the live load is small, so it is always checked too.
    if (kinds.count("dead") &&
        std::none_of(combos.begin(), combos.end(),
                     [](const LoadCombo& c) { return c.name == "DEAD_ONLY"; })) {
        combos.push_back(get_combo("DEAD_ONLY"));
    }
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

    const nlohmann::json left_out = loads_not_included(doc, combos);
    std::vector<std::string> missing_loads;
    std::set<std::string> named;
    for (const nlohmann::json& load : left_out) {
        const std::string kind = load["kind"].get<std::string>();
        if (named.insert(kind).second) {
            missing_loads.push_back("the " + kind + " load, which is in no load combination checked here");
        }
    }
    if (kinds.count("wind")) {
        missing_loads.push_back("the combinations in which wind governs, including uplift");
    }

    nlohmann::json results = nlohmann::json::array();
    std::set<std::string> failed, incomplete;
    std::string first_failure, first_missing;
    double worst = 0.0;
    for (size_t index = 0; index < rows.size(); ++index) {
        const AnalysisRow& row = rows[index];
        const StructuralElement* el = nullptr;
        for (const StructuralElement& e : doc.elements) {
            if (e.id == row.element_id) {
                el = &e;
                break;
            }
        }
        if (!el) throw std::runtime_error("analysis returned an unknown structural element");

        nlohmann::json checked;
        std::string unavailable;
        if (el->element_type == "footing") {
            unavailable = "footing capacity requires soil bearing and reinforced-concrete design inputs";
        } else if (el->element_type == "stud_wall") {
            unavailable = "a stud wall is not checked: its studs, plates and sheathing are not modelled";
        } else {
            try {
                checked = check_member(row.to_dict(),
                                       section_for(*el, row.ends_laterally_supported),
                                       el->material).to_dict();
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
        const double service_deflection_mm = std::abs(service_rows.at(index).deflection_mm);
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
        for (const std::string& what : missing_loads) checked["missing_checks"].push_back(what);

        const double dc = checked["dc_ratio"].get<double>();
        const bool gaps = !checked["missing_checks"].empty();
        if (checked["dc_buckling"].get<double>() > 0.0) {
            checked["buckling_basis"] =
                "member length between its ends, pinned ends (K = 1), weaker axis";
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
    nlohmann::json out = {
        {"load_combo", params.value("load_combo", nlohmann::json("DEAD_LIVE"))},
        {"load_combos_checked", std::move(combos_checked)},
        {"units", {{"force", "N"}, {"moment", "N*mm"}, {"displacement", "mm"}}},
        {"complete", complete},
        {"passed", complete && failed.empty()},
        {"loads_not_included", left_out},
        {"self_weight_included", false},
        {"limitations",
         {kSelfWeightNote,
          "Never checked here: connections, net section at holes, bases and foundations, and "
          "seismic and other load combinations not listed in load_combos_checked."}},
        {"disclaimer", kCheckDisclaimer},
        {"results", std::move(results)}};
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
