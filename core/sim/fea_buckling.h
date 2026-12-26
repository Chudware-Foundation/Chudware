#pragma once

#include <array>
#include <string>
#include <vector>
#include "sim/remote_point.h"
#include "sim/sim_cancel.h"

namespace chudware::sim {
// One face of a tet10 element under pressure: its corners, turning to the left as seen from
// outside, then the nodes between corners 0-1, 1-2 and 2-0.
struct FeaPressureFacet {
    std::array<int, 6> nodes{};
    double mpa = 0.0;  // positive pushes into the part
};

struct FeaBucklingResult {
    std::vector<double> load_factors;
    std::vector<double> mode_shapes;
    std::vector<double> reference_displacement;  // at the reference load, three per node
    std::vector<double> reference_von_mises;     // at the reference load, one per node
    std::vector<unsigned char> summary_node;     // 0 beside a fixture, as in a static study
    // Whether the pressure turns with the surface, as that of a fluid does, or keeps its direction,
    // as a solid that presses may. The part is solved for whichever buckles it first.
    bool pressure_turns = false;
    // How much too high the lowest factor reads because of the mesh, as a fraction of it. An
    // estimate (fea_mesh_energy_error), and too low itself on a very coarse mesh. NaN for tet4.
    double mesh_error = 0.0;
    int n_modes = 0;
    int n_nodes = 0;
    int n_dof = 0;
    bool ok = false;
    std::string error;
};

// Linear bifurcation about the elastic reference-load equilibrium:
// K phi = -lambda K_G phi. Positive factors below max_load_factor, lowest first.
// `nodal_forces` holds the whole load. `pressure` names the part of it that comes from pressure, and
// `arms` the forces of it that act at a point off their face.
FeaBucklingResult fea_buckling_solve(
    const std::vector<double>& points, const std::vector<int>& tets,
    double E_mpa, double nu, const std::vector<int>& fixed_nodes,
    const std::vector<double>& nodal_forces, int n_modes = 4,
    int nodes_per_elem = 4, double max_load_factor = 1e4,
    const SimCancelToken& cancel_token = {},
    const std::vector<FeaPressureFacet>& pressure = {},
    const std::vector<LeverArm>& arms = {});
}
