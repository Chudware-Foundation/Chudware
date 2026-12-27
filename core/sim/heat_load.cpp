#include "sim/heat_load.h"

#include <algorithm>
#include <cmath>

namespace chudware::sim {

using nlohmann::json;

std::string read_heat_load(const json& study, const std::vector<double>& points, const std::vector<int>& tets,
                           int nodes_per_elem, const std::function<json(const json&)>& solve_heat, HeatLoad& load,
                           std::vector<std::string>& warnings) {
    const json& given = study["temperature"];
    if (!given.is_object()) return "temperature must be an object with uniform_c or heat";
    for (const auto& [key, value] : given.items())
        if (key != "uniform_c" && key != "heat" && key != "reference_c" && key != "share")
            return "temperature has the unknown key '" + key + "'. It takes uniform_c or heat, and reference_c";
    if (given.contains("uniform_c") == given.contains("heat")) return "temperature needs either uniform_c or heat";
    const auto number = [&](const char* key, double otherwise, double& out) {
        out = otherwise;
        if (!given.contains(key)) return true;
        if (!given[key].is_number()) return false;
        out = given[key].get<double>();
        return std::isfinite(out) && out >= -273.15;
    };
    double reference = 0.0, share = 1.0, uniform = 0.0;
    if (!number("reference_c", 20.0, reference) || !number("uniform_c", 20.0, uniform))
        return "temperature.reference_c and uniform_c must be numbers in degrees Celsius, not below -273.15";
    if (!number("share", 1.0, share)) return "temperature.share must be a number";
    const std::size_t nodes = points.size() / 3;
    if (given.contains("heat")) {
        const json& heat = given["heat"];
        if (!heat.is_object()) return "temperature.heat must be an object with fixtures and loads of a heat study";
        json one = {{"points", points}, {"tets", tets}, {"nodes_per_elem", nodes_per_elem}};
        for (const auto& [key, value] : heat.items()) {
            if (key != "fixtures" && key != "loads" && key != "transient" && key != "material")
                return "temperature.heat has the unknown key '" + key + "'. It takes fixtures, loads, transient and material";
            one[key] = value;
        }
        if (!one.contains("material")) {
            one["material"] = study.value("material", json::object());
            // The heat solve knows one conductivity.
            if (one["material"].contains("per_body"))
                return "temperature.heat takes one conductivity for all parts. Give temperature.heat.material, or a "
                       "uniform_c for parts of different materials";
            one["material"].erase("plasticity");
        }
        const json out = solve_heat(one);
        if (!out.value("ok", false)) return "the heat study failed: " + out.value("error", std::string("no reason given"));
        load.temperature_c = out["temperature"].get<std::vector<double>>();
        if (out.contains("warnings"))
            for (const json& text : out["warnings"])
                if (text.is_string()) warnings.push_back(text.get<std::string>());
        load.report["source"] = one.contains("transient") ? "heat study, at its end" : "steady heat study";
        if (one.contains("transient")) load.report["at_s"] = one["transient"]["t_end_s"];
    } else {
        load.temperature_c.assign(nodes, uniform);
        load.report["source"] = "one temperature";
    }
    if (load.temperature_c.size() != nodes) return "the heat study gave no temperature for every node";
    load.rise_k.resize(nodes);
    for (std::size_t i = 0; i < nodes; ++i) load.rise_k[i] = share * (load.temperature_c[i] - reference);
    const auto [low, high] = std::minmax_element(load.temperature_c.begin(), load.temperature_c.end());
    load.report["reference_c"] = reference;
    load.report["min_c"] = *low;
    load.report["max_c"] = *high;
    return "";
}

std::string held_heat(const HeatLoad& load, const std::vector<int>& tets, int nodes_per_elem,
                      const std::function<FeaMaterial(std::size_t)>& material_of, std::vector<double>& held_mpa) {
    const std::size_t per = static_cast<std::size_t>(nodes_per_elem), elements = tets.size() / per;
    held_mpa.assign(elements * 4, 0.0);
    for (std::size_t e = 0; e < elements; ++e) {
        const FeaMaterial m = material_of(e);
        if (!std::isfinite(m.alpha_per_k))
            return "a temperature needs the thermal expansion of every material: give material.alpha_per_k "
                   "(steel about 1.2e-5, aluminium about 2.3e-5)";
        for (std::size_t c = 0; c < 4; ++c)
            held_mpa[4 * e + c] = m.E_mpa * m.alpha_per_k * load.rise_k[static_cast<std::size_t>(tets[per * e + c])] /
                                  (1.0 - 2.0 * m.nu);
    }
    return "";
}

}  // namespace chudware::sim
