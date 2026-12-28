// The stress in a material that is not equally strong in all directions, under a load or while its supports shake: along its
// own axes, each against its own strength.
#pragma once

#include <array>
#include <string>
#include <utility>
#include <vector>

#include <Eigen/Core>
#include <nlohmann/json.hpp>

#include "sim/fea_vibration.h"
#include "sim/shaken_joint.h"

namespace chudware::sim {

struct DirectionalBody {
    std::string name;                          // as in "body 2", or "the part"
    int node_begin = 0, node_end = 0;
    Eigen::Matrix3d axes;                      // its directions 1, 2 and 3 as rows
    std::array<double, 6> strength_mpa{};      // along 1, 2, 3 and in shear 12, 23, 13; 0: not known
    // Of the facing of a sandwich panel (facing_wrinkling.h) instead, with 3 square to it:
    double wrinkles_at_mpa = 0.0, thick_mm = 0.0, half_wave_mm = 0.0;
    std::string core;                          // what it lies on
    bool on_cells = false;                     // a honeycomb
};

// The "directional" of a static study: the highest stress along each direction of these bodies under the movement `u`.
nlohmann::json loaded_directions(std::vector<DirectionalBody> bodies, const std::vector<double>& points, const std::vector<int>& tets,
                                 const std::vector<int>& fixed_nodes, const FeaMaterials& materials, const std::vector<double>& u,
                                 std::vector<std::string>& warnings);

// Its stress in each term of the movement (ShakenPart::steady_shape, then every mode).
struct DirectionsWhileShaken {
    struct Body {
        DirectionalBody is;
        std::vector<int> nodes;
        std::vector<std::array<std::pair<int, double>, 3>> across;  // of a facing: what lies on its other side, by shares
        std::vector<std::uint8_t> beside;  // of nodes: 1 in the two rows of elements at a held face, where stress follows the mesh
        Eigen::MatrixXd stress;            // six rows for each node, MPa, along its own directions
        Eigen::VectorXd steady;            // of a steady load, empty without one
    };
    std::vector<Body> bodies;
};
DirectionsWhileShaken directions_while_shaken(std::vector<DirectionalBody> bodies, const ShakenPart& part);

// The "directional" of a shaking block. `r` is what the shaking of that kind gave, `what` its name for the reader.
nlohmann::json shaken_directions(const DirectionsWhileShaken& of, const ShakenPart& part, const ShakenStress& r, Shaking kind,
                                 double sigmas, const char* what, std::vector<std::string>& warnings);

}  // namespace chudware::sim
