#pragma once

#include <string>
#include <memory>
#include <vector>
#include "sim/fea_static.h"
#include "sim/load_stiffness.h"
#include "sim/sim_cancel.h"

namespace chudware::sim {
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
    bool crowded = false;  // many modes lie close to the lowest one
    int n_modes = 0;
    int n_nodes = 0;
    int n_dof = 0;
    bool ok = false;
    std::string error;
};

// Linear bifurcation about the elastic reference-load equilibrium:
// K phi = -lambda K_G phi. Positive factors below max_load_factor, lowest first. `roller_dofs`
// (3 * node + axis) are held in that one direction; together with fixed_nodes and `ties`, springs between nodes, they must hold the part.
// `earlier` is an answer for the same part and load with fewer modes, which makes this one faster.
FeaBucklingResult fea_buckling_solve(
    const std::vector<double>& points, const std::vector<int>& tets,
    double E_mpa, double nu, const std::vector<int>& fixed_nodes,
    const SteadyLoad& load, int n_modes = 4,
    int nodes_per_elem = 4, double max_load_factor = 1e4,
    const SimCancelToken& cancel_token = {}, const std::vector<int>& roller_dofs = {},
    const std::vector<BondSpring>& ties = {}, const FeaBucklingResult* earlier = nullptr);

// The part under the growing load that fea_buckling_solve was given, with the `reference_displacement` and `pressure_turns` that it answered.
// Keeps references to the mesh and the load. Its calls throw std::runtime_error when there is no answer, also when cancelled.
class LoadedPart {
public:
    LoadedPart(const std::vector<double>& points, const std::vector<int>& tets, double E_mpa, double nu, const std::vector<int>& fixed_nodes,
               const SteadyLoad& load, const std::vector<double>& reference_displacement, bool pressure_turns, int nodes_per_elem,
               const SimCancelToken& cancel_token = {}, const std::vector<int>& roller_dofs = {}, const std::vector<BondSpring>& ties = {});
    ~LoadedPart();
    LoadedPart(const LoadedPart&) = delete;
    LoadedPart& operator=(const LoadedPart&) = delete;

    // How far the elastic part moves under `factor` times the load, over `factor`. A load beside the axis of a column bends it, and then
    // stands farther beside it: (K + factor G) u = f. Empty when the part buckles at that load or below it.
    std::vector<double> movement(double factor);
    // The lowest load factor, `most` or less, at which the part gives way when its metal softens wherever the stress of that movement is above
    // half of `yield_mpa`, by the rule of buckling_with_yielding. That one asks how much each elastic shape loses; here the shape is free, so
    // this finds a stocky limb that yields beside a slender one that buckles first.
    double gives_way_at(double yield_mpa, double most);

private:
    struct State;
    std::unique_ptr<State> state_;
};
}
