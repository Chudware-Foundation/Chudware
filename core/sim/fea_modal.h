// Modal FEA on tet4 meshes — C++ port of engine/sim/fea_modal.py.
//
// The lowest n_modes natural frequencies + mode shapes of K phi = omega^2 M phi via
// shift-invert generalized eigensolution at sigma=0 (Spectra::SymGEigsShiftSolver in
// place of scipy.sparse.linalg.eigsh). Both tet4 and tet10 (2nd-order) elements are
// supported, each with the matching CONSISTENT mass matrix. tet10 is strongly preferred
// for slender/bending modes: linear tet4 is over-stiff and mesh-orientation-dependent,
// which on a square cross-section splits the (theoretically degenerate) first bending
// PAIR by ~10% and biases the frequency low on a coarse mesh (Bug N-1). Quadratic tet10
// captures bending far better, collapsing that split and removing the bias. Units: mm /
// MPa / g, so omega[rad/s] = sqrt(eigenvalue * 1e6), freq[Hz] = omega / 2pi.
#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>
#include "sim/fea_static.h"
#include "sim/load_stiffness.h"
#include "sim/remote_point.h"
#include "sim/sim_cancel.h"

namespace chudware::sim {

struct FeaModalResult {
    std::vector<double> freqs_hz;     // n_modes, sorted ascending
    std::vector<double> mode_shapes;  // n_modes * n * 3, unit-max-normalized, row-major
    // Of a part that turns, its points run in ellipses. Each shape a quarter of a swing after `mode_shapes`, in the
    // same size: a point moves as mode_shapes * cos + quarter_shapes * sin. Empty when the part does not turn.
    std::vector<double> quarter_shapes;
    // n_modes * 3, empty when the part turns: phi^T M r_axis / phi^T M phi for a unit rigid translation of the WHOLE
    // body along x, y, z (supports move too), with the consistent mass matrix. This times
    // the mode shape is the part of a base motion that mode carries. Mesh-independent.
    std::vector<double> participation;
    // n_modes * 6, empty when the part turns: how much of the part's mass each mode carries when its supports shake along
    // x, y and z, in g, and of its moments of inertia when they turn about those axes through the centre of mass, in
    // g mm^2: (phi^T M r)^2 / phi^T M phi. Over all modes of the mesh they add up to `movable_mass`, which is `rigid_mass`,
    // the whole of the part, less what sits at the supports themselves (SOLVER_VERIFICATION.md, P13).
    std::vector<double> effective_mass;
    std::array<double, 6> movable_mass{}, rigid_mass{};
    std::vector<double> modal_mass;  // n_modes, phi^T M phi with `mode_shapes`, g; empty when the part turns
    double mass_g = 0.0;
    std::array<double, 3> mass_center{};
    // How much too high each frequency reads because of the mesh, as a fraction of it. An estimate
    // (fea_mesh_energy_error), too low itself on a very coarse mesh. NaN for a rigid motion and tet4.
    std::vector<double> mesh_error;
    // n*3, mm: how the part moves when its supports accelerate steadily by one g along `steady_direction`.
    std::vector<double> steady_shape;
    std::vector<std::vector<double>> more_steady_shapes;  // the same along each of `more_directions`
    // With a `swinging_force` instead, `steady_shape` is how the part bends under it when it does not swing, without its motion
    // as a whole if nothing holds it, and this is what stands for `participation` along the direction in ShakenPart, one a mode.
    std::vector<double> force_participation;
    // With `steady_direction`: what the supports hold (3 * node + axis), and the force of each on the part, N. A column for
    // `steady_shape` and one for every mode as `mode_shapes` has it; and those under the steady load.
    std::vector<int> held_dofs;
    Eigen::MatrixXd held_force;
    Eigen::MatrixXd more_held_force;  // a column for each of `more_steady_shapes`
    Eigen::VectorXd held_load;
    // n*3, mm: how the part moves under the steady load it vibrates with.
    std::vector<double> load_displacement;
    // The largest movement under the load over the largest of `load_displacement`, where that matters. The modes are then those of the part as it
    // really stands and is stressed (large_movement.h). 1 elsewhere.
    double stretched_share = 1.0;
    // n*3, mm: that movement where the whole balance gave it, empty elsewhere. `held_load` then holds its pull too.
    std::vector<double> load_stands;
    // With pressure in that load: about each frequency when the pressure keeps its direction, as that of a
    // solid may, instead of turning with the surface like a fluid's. 0 when the part would then buckle.
    std::vector<double> fixed_direction_hz;
    // Whether it is proven that no mode is missing up to the last one given (SOLVER_VERIFICATION.md, P13). A mode that is
    // known to be missing is an error.
    bool all_counted = false;
    bool searched_twice = false;  // with `little_memory`, where even a count does not fit: a second search from other shapes found no more
    int modes_below = -1;  // with `up_to_hz`: how many modes lie below it; -1 when that could not be counted
    bool mass_reached = false;  // with `mass_percent`: whether the modes given move that much
    int n_rigid_modes = 0;  // how many of them, at 0 Hz, are motions of the part as a whole that its supports let it make
    int n_modes = 0;
    int n_nodes = 0;
    int n_dof = 0;
    bool ok = false;
    std::string error;  // non-empty when ok==false
};

// A mass at `at`, tied to the mean motion and turn of a face. `inertia`, g mm^2 about x, y and z through `at`, is what
// resists turning; a point has none. Not for a part that turns.
struct FeaAttachedMass {
    double mass_g = 0.0;
    Eigen::Vector3d at = Eigen::Vector3d::Zero();
    RemotePoint tie;
    Eigen::Vector3d inertia = Eigen::Vector3d::Zero();
};

// Solve for the lowest n_modes free-vibration modes. BCs arrive resolved (fixed_nodes
// pin all 3 DOFs). Empty fixed_nodes => free-free analysis. `nodes_per_elem` selects the
// element type: 4 (tet4, the connectivity is 4 ints/elem) or 10 (tet10, 10 ints/elem).
// `materials`, when not empty, gives every element its own E, nu and density in place of the
// scalar ones, or its own stiffness in every direction. `ties` bond separate bodies (BondTies in fea_contact.h). With a `load`, the part vibrates
// about its rest position under it; that needs supports and tet10 elements. With `load->spin` the supports
// turn with the part, and the frequencies are those that the part itself feels. `roller_dofs` (3 * node + axis)
// are held in that one direction. What the supports leave of the rigid motions comes first, at 0 Hz.
// `joints` are more springs between the bodies (TightJoint in fea_bolts.h).
// With `up_to_hz` the modes below it are counted first, and all of them and the next one are given, but at least `n_modes`
// and at most kMostModes, or fewer of a large model (20 of one with a million unknowns).
// With `mass_percent` modes are added, up to the same limit, until together they move that much of `movable_mass` along each of
// x, y and z. That needs supports and a part that does not turn.
// `more_directions` are more of the kind of `steady_direction`, which they need. With `only_shapes` the frequencies and their
// shapes are all that is wanted: `mesh_error` and `movable_mass` stay empty. `swinging_force`, n*3 in N, may act on a part
// that nothing holds. It is not for a part that turns, nor together with `steady_direction`. With `little_memory` the
// stiffness is not factored (block_modes.h): for ten-node elements without a `load`. Never throws.
inline constexpr int kMostModes = 200;
int fea_most_modes(int n_dof);  // that a large model is given beyond those asked for
FeaModalResult fea_modal_solve(const std::vector<double>& points, const std::vector<int>& tets,
                               double E_mpa, double nu, double density_g_cm3,
                               const std::vector<int>& fixed_nodes, int n_modes,
                               int nodes_per_elem = 4,
                               const SimCancelToken& cancel_token = {},
                               const std::vector<FeaAttachedMass>& attached = {},
                               const FeaMaterials& materials = {},
                               const std::vector<BondSpring>& ties = {},
                               const std::optional<Eigen::Vector3d>& steady_direction = {},
                               const std::optional<SteadyLoad>& load = {},
                               const std::vector<int>& roller_dofs = {}, double up_to_hz = 0.0,
                               const std::vector<RowSpring>& joints = {}, double mass_percent = 0.0,
                               const std::vector<Eigen::Vector3d>& more_directions = {}, bool only_shapes = false,
                               const std::vector<double>& swinging_force = {}, bool little_memory = false);

// Peak memory of that solve in bytes without the resident process, from the graph of this very mesh (see
// fea_direct_storage_bytes). `coupled` are node pairs that something other than an element joins. 0 when it cannot be told.
uint64_t fea_modal_storage_bytes(const std::vector<int>& elements, int nodes_per_elem, uint64_t n_nodes, int n_modes,
                                 const std::vector<std::array<int, 2>>& coupled = {}, bool turns = false);
// The same with `little_memory`.
uint64_t fea_modal_search_storage_bytes(const std::vector<int>& elements, uint64_t n_nodes, int n_modes,
                                        const std::vector<std::array<int, 2>>& coupled = {});

}  // namespace chudware::sim
