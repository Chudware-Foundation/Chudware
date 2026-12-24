// Whether a static result grows in proportion to its load, so that a picture at part of the load
// may show that part of the result. Contact opens and closes and yielded metal flows, so there the
// states between no load and full load are not known from the final one. No GUI types: host.
#pragma once

#include <nlohmann/json.hpp>

namespace chudware::sim {

inline bool proportional_to_load(const nlohmann::json& result) {
    if (!result.is_object()) return false;
    if (const auto it = result.find("plasticity"); it != result.end() && it->is_object() &&
        it->value("max_equivalent_plastic_strain", 1.0) > 0.0)
        return false;
    if (result.contains("bolts") && !result["bolts"].empty()) return false;
    const auto contact = result.find("contact");
    if (contact == result.end() || !contact->is_object()) return true;
    // Parts that are only bonded share one linear solve.
    const auto interfaces = contact->find("interfaces");
    return interfaces != contact->end() && interfaces->is_object() &&
           interfaces->contains("contact") && (*interfaces)["contact"].empty();
}

}  // namespace chudware::sim
