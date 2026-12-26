#include "sim/body_load.h"

#include <array>
#include <cmath>

#include <Eigen/Dense>

#include "sim/fea_element.h"

namespace chudware::sim {
namespace {

using nlohmann::json;
using Vec = Eigen::Vector3d;

constexpr double kGravity = 9806.65;        // mm/s^2
constexpr double kNewtonPerGramMm = 1e-6;   // 1 g * 1 mm/s^2

bool read_vector(const json& value, Vec& out) {
    if (!value.is_array() || value.size() != 3) return false;
    for (std::size_t k = 0; k < 3; ++k) {
        if (!value[k].is_number() || !std::isfinite(value[k].get<double>())) return false;
        out(static_cast<Eigen::Index>(k)) = value[k].get<double>();
    }
    return true;
}

}  // namespace

Vec BodyLoads::pull(const Vec& x) const {
    const double omega = rpm * 2.0 * std::acos(-1.0) / 60.0;
    const Vec r = x - at;
    return factor * (kGravity * gravity_g + omega * omega * (r - axis * axis.dot(r)) - alpha.cross(r));
}

std::string read_body_loads(const json& study, BodyLoads& loads) {
    loads = {};
    if (const auto g = study.find("gravity_g"); g != study.end() && !g->is_null())
        if (!read_vector(*g, loads.gravity_g)) return "gravity_g needs three numbers, in g: [0, 0, -1] is the own weight with Z up";
    if (const auto times = study.find("body_load_factor"); times != study.end()) {
        if (!times->is_number() || !std::isfinite(times->get<double>())) return "body_load_factor must be a number";
        loads.factor = times->get<double>();
    }
    const auto turn = study.find("rotation");
    if (turn == study.end() || turn->is_null()) return {};
    if (!turn->is_object()) return "rotation must be {axis: [x, y, z], at: [x, y, z], rpm: number, alpha_rad_s2: [x, y, z]}";
    for (const auto& [key, value] : turn->items())
        if (key != "axis" && key != "at" && key != "rpm" && key != "alpha_rad_s2") return "rotation has an unknown key: " + key;
    if (turn->contains("at") && !read_vector((*turn)["at"], loads.at)) return "rotation.at needs three numbers, in mm";
    if (turn->contains("alpha_rad_s2") && !read_vector((*turn)["alpha_rad_s2"], loads.alpha))
        return "rotation.alpha_rad_s2 needs three numbers";
    if (!loads.alpha.isZero(0.0) && !turn->contains("rpm")) return {};  // it starts from rest
    if (!turn->contains("axis") || !read_vector((*turn)["axis"], loads.axis) || !(loads.axis.norm() > 0.0) ||
        !std::isfinite(loads.axis.norm()))
        return "rotation.axis needs three numbers that give a direction";
    loads.axis.normalize();
    const auto rpm = turn->find("rpm");
    if (rpm == turn->end() || !rpm->is_number() || !std::isfinite(rpm->get<double>()) || rpm->get<double>() < 0.0)
        return "rotation.rpm needs a number of 0 or more";
    loads.rpm = rpm->get<double>();
    return {};
}

std::string add_body_loads(const BodyLoads& loads, const std::vector<double>& points, const std::vector<int>& tets,
                           int nodes_per_elem, const std::function<double(std::size_t)>& density_of,
                           std::vector<double>& nodal_forces, BodyLoadSum& sum) {
    if (nodes_per_elem != 4 && nodes_per_elem != 10) return "own weight and rotation need a mesh of tetrahedra";
    using Mass = Eigen::Matrix<double, 10, 10>;
    constexpr int kEdges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};  // of nodes 4 to 9, as in tet10_mass
    // One straight element of unit volume. A straight element of any shape has this matrix times its volume.
    std::array<Vec, 10> unit{Vec::Zero(), Vec::UnitX(), Vec::UnitY(), Vec::UnitZ()};
    for (int m = 0; m < 6; ++m) unit[static_cast<std::size_t>(4 + m)] = 0.5 * (unit[static_cast<std::size_t>(kEdges[m][0])] + unit[static_cast<std::size_t>(kEdges[m][1])]);
    const Mass straight = 6.0 * tet10_mass(1.0, unit);

    const std::size_t npe = static_cast<std::size_t>(nodes_per_elem);
    for (std::size_t e = 0; e < tets.size() / npe; ++e) {
        const double density = density_of(e);
        if (!(density > 0.0) || !std::isfinite(density)) return "own weight and rotation need density_g_cm3 of every material";
        std::array<Vec, 10> at;
        Eigen::Matrix<double, 10, 3> pull = Eigen::Matrix<double, 10, 3>::Zero();
        for (std::size_t j = 0; j < npe; ++j) {
            at[j] = RemotePoint::node(points, tets[e * npe + j]);
            pull.row(static_cast<Eigen::Index>(j)) = loads.pull(at[j]).transpose();
        }
        const double grams = 1e-3 * density * std::abs((at[1] - at[0]).cross(at[2] - at[0]).dot(at[3] - at[0])) / 6.0;
        Eigen::Matrix<double, 10, 3> force = Eigen::Matrix<double, 10, 3>::Zero();
        if (npe == 4) {
            const Eigen::RowVector3d all = pull.topRows<4>().colwise().sum();
            for (int j = 0; j < 4; ++j) force.row(j) = grams / 20.0 * (all + pull.row(j));
            sum.mass_g += grams;
        } else {
            double bend = 0.0, longest = 0.0;
            for (std::size_t m = 0; m < 6; ++m) {
                const Vec &a = at[static_cast<std::size_t>(kEdges[m][0])], &b = at[static_cast<std::size_t>(kEdges[m][1])];
                bend = std::max(bend, (at[4 + m] - 0.5 * (a + b)).norm());
                longest = std::max(longest, (b - a).norm());
            }
            const Mass mass = bend <= 1e-9 * longest ? Mass(grams * straight) : tet10_mass(1e-3 * density, at);
            if (!(mass.sum() > 0.0) || !mass.allFinite()) return "element " + std::to_string(e) + " is folded";
            force = mass * pull;
            sum.mass_g += mass.sum();
        }
        for (std::size_t j = 0; j < npe; ++j) {
            const Vec f = kNewtonPerGramMm * force.row(static_cast<Eigen::Index>(j)).transpose();
            sum.force_n += f;
            for (std::size_t k = 0; k < 3; ++k)
                nodal_forces[3 * static_cast<std::size_t>(tets[e * npe + j]) + k] += f(static_cast<Eigen::Index>(k));
        }
    }
    return {};
}

Vec add_attached_mass(const BodyLoads& loads, double mass_g, const Vec& at, const RemotePoint& tie,
                       const std::vector<double>& points, std::vector<double>& nodal_forces, BodyLoadSum& sum) {
    const Vec force = kNewtonPerGramMm * mass_g * loads.pull(at), moment = (at - tie.centroid).cross(force);
    for (std::size_t i = 0; i < tie.nodes.size(); ++i) {
        const Vec f = tie.nodal_force(points, i, force, moment);
        for (std::size_t k = 0; k < 3; ++k) nodal_forces[3 * static_cast<std::size_t>(tie.nodes[i]) + k] += f(static_cast<Eigen::Index>(k));
    }
    sum.force_n += force;
    return force;
}

}  // namespace chudware::sim
