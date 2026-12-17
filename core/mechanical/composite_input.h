// Common material resolution and strict input checks for the section and solid solvers.
#pragma once

#include "mechanical/mechanical.h"
#include "materials/materials.h"
#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace chudware::mechanical::composite_input {
inline void fields(const json& obj, std::initializer_list<std::string> allowed) {
    if (!obj.is_object()) throw MechError("Expected an object");
    for (const auto& item : obj.items())
        if (std::find(allowed.begin(), allowed.end(), item.key()) == allowed.end())
            throw MechError("Unknown field: " + item.key());
}

inline double number(const json& obj, const char* key) {
    if (!obj.contains(key) || !obj.at(key).is_number())
        throw MechError(std::string("missing or non-numeric ") + key);
    const double x = obj.at(key).get<double>();
    if (!std::isfinite(x)) throw MechError(std::string(key) + " must be finite");
    return x;
}

inline double positive(const json& obj, const char* key) {
    const double x = number(obj, key);
    if (x <= 0) throw MechError(std::string(key) + " must be positive");
    return x;
}

inline std::string label(const json& obj, const char* key) {
    if (obj.contains(key) && obj.at(key).is_string()) {
        const auto& s = obj.at(key).get_ref<const std::string&>();
        if (s.find_first_not_of(" \t\r\n") != std::string::npos) return s;
    }
    throw MechError(std::string("Missing or empty ") + key);
}

inline json resolve(const std::string& id, const json& custom) {
    if (custom.contains(id)) {
        const auto& card = custom.at(id);
        fields(card, {"mechanical", "source", "condition", "reinforcement"});
        label(card, "source");
        label(card, "condition");
        label(card, "reinforcement");
        if (!card.contains("mechanical") || !card.at("mechanical").is_object())
            throw MechError("Missing mechanical data for " + id);
        return card;
    }
    const json rec = materials::get(id);
    if (!rec.is_object() || rec.value("constitutive_model", "") != "orthotropic_plane_stress")
        throw MechError(
            "Expected a plane-stress lamina, got " + id +
            ". Use ud_carbon_epoxy_55, ud_eglass_epoxy_55, ud_aramid_epoxy_55 or a custom card.");
    if (!rec.contains("mechanical") || !rec.contains("provenance"))
        throw MechError("Incomplete material registry record: " + id);
    const auto& prov = rec.at("provenance");
    return {{"key", id},
            {"mechanical", rec.at("mechanical")},
            {"condition", label(rec, "condition")},
            {"reinforcement", label(rec, "reinforcement")},
            {"source", label(prov, "source")},
            {"url", prov.value("url", json())}};
}

// json::dump serializes non-finite values as null, which could hide a bad solve.
inline void check_finite(const json& value) {
    if (value.is_number_float() && !std::isfinite(value.get<double>()))
        throw MechError("Non-finite result. Check dimensions, loads and property units.");
    if (value.is_structured())
        for (const auto& child : value) check_finite(child);
}
}  // namespace chudware::mechanical::composite_input
