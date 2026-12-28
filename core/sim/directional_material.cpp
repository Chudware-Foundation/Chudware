#include "sim/directional_material.h"

#include <algorithm>
#include <cmath>
#include <iterator>

#include <Eigen/Dense>

namespace chudware::sim {
namespace {

using Six = Eigen::Matrix<double, 6, 6>;
constexpr const char* kModuli[] = {"E1_mpa", "E2_mpa", "E3_mpa", "G12_mpa", "G23_mpa", "G13_mpa"};  // xx, yy, zz, xy, yz, xz
constexpr const char* kRatios[] = {"nu12", "nu13", "nu23"};

// What turns strain in the axes of the part into strain along `axes`, its rows.
Six strain_along(const Eigen::Matrix3d& axes) {
    constexpr int at[6][2] = {{0, 0}, {1, 1}, {2, 2}, {0, 1}, {1, 2}, {0, 2}};
    Six turn;
    for (int column = 0; column < 6; ++column) {
        Eigen::Matrix3d strain = Eigen::Matrix3d::Zero();
        const auto [i, j] = at[column];
        strain(i, j) = strain(j, i) = i == j ? 1.0 : 0.5;
        const Eigen::Matrix3d own = axes * strain * axes.transpose();
        for (int row = 0; row < 6; ++row) turn(row, column) = own(at[row][0], at[row][1]) * (row < 3 ? 1.0 : 2.0);
    }
    return turn;
}

}  // namespace

bool is_directional(const nlohmann::json& material) { return material.is_object() && material.contains("E1_mpa"); }

DirectionalMaterial read_directional(const nlohmann::json& material) {
    DirectionalMaterial out;
    const auto refuse = [&](std::string why) {
        out.error = "a material with E1_mpa needs " + std::move(why);
        return out;
    };
    const auto number = [&](const char* key) {
        return material.contains(key) && material[key].is_number() ? material[key].get<double>() : std::nan("");
    };
    for (const char* key : {"E_mpa", "nu", "yield_mpa", "endurance_mpa", "ultimate_mpa", "alpha_per_k", "plasticity"})
        if (material.contains(key) && !material[key].is_null())
            return refuse("no " + std::string(key) + ": one number cannot hold in every direction. Leave it out");
    Six compliance = Six::Zero();
    for (int i = 0; i < 6; ++i) {
        const double modulus = number(kModuli[i]);
        if (!std::isfinite(modulus) || !(modulus > 0.0))
            return refuse(std::string(kModuli[i]) + " above 0. Give all of E1, E2, E3, G12, G23 and G13. A honeycomb core has almost "
                          "none of E1, E2 and G12: give 1 MPa");
        compliance(i, i) = 1.0 / modulus;
        if (i < 3) out.largest_modulus_mpa = std::max(out.largest_modulus_mpa, modulus);
    }
    if (material.contains("strength_mpa") && !material["strength_mpa"].is_null()) {
        const nlohmann::json& strengths = material["strength_mpa"];
        constexpr const char* kKeys[] = {"1", "2", "3", "12", "23", "13"};
        const char* form = "strength_mpa as an object with any of 1, 2, 3, 12, 23 and 13, each above 0: {\"13\": 2.1, \"23\": 1.2}";
        if (!strengths.is_object() || strengths.empty()) return refuse(form);
        for (const auto& [key, value] : strengths.items()) {
            const auto at = std::find(std::begin(kKeys), std::end(kKeys), key);
            if (at == std::end(kKeys) || !value.is_number() || !std::isfinite(value.get<double>()) || !(value.get<double>() > 0.0)) return refuse(form);
            out.strength_mpa[static_cast<std::size_t>(at - std::begin(kKeys))] = value.get<double>();
        }
    }
    constexpr int between[3][2] = {{0, 1}, {0, 2}, {1, 2}};
    for (int i = 0; i < 3; ++i) {
        const double ratio = number(kRatios[i]);
        if (!std::isfinite(ratio)) return refuse(std::string(kRatios[i]) + ". Give all of nu12, nu13 and nu23");
        const auto [a, b] = between[i];
        compliance(a, b) = compliance(b, a) = -ratio * compliance(a, a);
    }
    // Scaled to ones on the diagonal, so that a soft direction does not look like an impossible one.
    const Eigen::Matrix<double, 6, 1> scale = compliance.diagonal().cwiseSqrt().cwiseInverse();
    const Six even = scale.asDiagonal() * compliance * scale.asDiagonal();
    const Eigen::LLT<Six> factor(even);
    if (factor.info() != Eigen::Success || factor.rcond() < 1e-6)
        return refuse("nu12, nu13 and nu23 that a real material can have. These would give back more work than was put in. Each must stay "
                      "below the root of the first modulus over the second: nu13 below sqrt(E1 / E3)");
    Eigen::Matrix3d axes;
    for (const auto& [key, row] : {std::pair{"axis1", 0}, std::pair{"axis3", 2}}) {
        const nlohmann::json at = material.value(key, nlohmann::json());
        Eigen::Vector3d axis = Eigen::Vector3d::Constant(std::nan(""));
        if (at.is_array() && at.size() == 3 && at[0].is_number() && at[1].is_number() && at[2].is_number())
            axis << at[0].get<double>(), at[1].get<double>(), at[2].get<double>();
        if (!axis.allFinite() || !(axis.norm() > 1e-9)) return refuse(std::string(key) + " as a direction [x, y, z] of the part");
        axes.row(row) = axis.normalized();
    }
    if (std::abs(axes.row(0).dot(axes.row(2))) > 0.02) return refuse("axis1 and axis3 at a right angle to each other");
    axes.row(0) = (axes.row(0) - axes.row(0).dot(axes.row(2)) * axes.row(2)).normalized();
    axes.row(1) = axes.row(2).cross(axes.row(0));
    out.axes = axes;
    const Six turn = strain_along(axes);
    const Six own = scale.asDiagonal() * factor.solve(Six::Identity()) * scale.asDiagonal();
    Six stiffness = turn.transpose() * own * turn;
    stiffness = (0.5 * (stiffness + stiffness.transpose())).eval();
    auto table = std::make_shared<std::array<double, 36>>();
    Eigen::Map<Six>(table->data()) = stiffness;
    out.stiffness_mpa = std::move(table);
    return out;
}

}  // namespace chudware::sim
