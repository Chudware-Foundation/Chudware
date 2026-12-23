// Guard shared by every isotropic solver. Header only: it needs no registry.
#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace chudware::materials {
// Why an isotropic study must not use this material, or "". Studies saved before the row
// "carbon fiber" lost its isotropic values still carry them: a lengthwise stiffness and strength
// (135 GPa, 1500 MPa) applied in every direction.
inline std::string isotropic_refusal(const nlohmann::json& m) {
    auto is = [&](const char* key, double value) {
        return m.is_object() && m.contains(key) && m[key].is_number() && m[key].get<double>() == value;
    };
    if (!is("E_mpa", 135000) || !is("yield_mpa", 1500)) return "";
    return "E_mpa 135000 with yield_mpa 1500 are the old \"carbon fiber\" values. A ply holds them only along its "
           "fibers and about 40 MPa across them. For carbon fiber use composite_layup or run_fea_composite with the "
           "real ply stack, or pick the quasi-isotropic carbon epoxy material. If your material really is equally "
           "strong in every direction, change yield_mpa slightly, to 1499 for example, and run again.";
}
}  // namespace chudware::materials
