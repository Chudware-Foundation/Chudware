// Linear-static FEA on tet4, tet10 and hex8 meshes.
//
// The default sparse direct solver follows the supernodal-LLT/LDLT/LU ladder. Explicit
// CHUDWARE_FEA_SOLVER=iccg selects bounded, incomplete-Cholesky preconditioned CG
// for linear elasticity and unilateral penalty contact, with no
// direct fallback. Assembly, material laws and stress/reaction recovery are shared.
//
// Boundary conditions arrive ALREADY RESOLVED to mesh nodes: a list of fixed node
// indices (each pins all 3 of its DOFs to zero) and a per-node force vector. The
// point-cloud fixture/load matching of run_static is reproduced by the caller (the
// parity harness uses the SAME Python helper), so this core is the pure linear-FEA
// kernel: assemble -> constrain -> solve -> recover stress.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "sim/large_movement.h"
#include "sim/sim_cancel.h"

namespace chudware::sim {

// A compact material table: one index per element, never a copy of its constants.
// An empty table selects the scalar solver arguments and requires an empty index map.
// Otherwise elem_material must contain exactly one valid index per mesh element.
struct FeaMaterial {
    double E_mpa;
    double nu;
    double yield_mpa;
    double density_g_cm3 = 0.0;  // read by the modal solve and by own weight and rotation
    double alpha_per_k = std::numeric_limits<double>::quiet_NaN();  // expansion per degree, NaN when not given
    // Of a material that is stiffer in some directions (directional_material.h): 6 by 6 in the axes of the part, order
    // xx, yy, zz, xy, yz, xz, shear as an angle. It replaces nu, and E_mpa is then the largest modulus. Such a
    // material cannot yield, and beside another one its stress counts in no peak and no safety factor.
    std::shared_ptr<const std::array<double, 36>> stiffness_mpa = nullptr;
};

struct FeaMaterials {
    std::vector<FeaMaterial> materials;
    std::vector<uint16_t> elem_material;
    // Heat, also with an empty table: the pressure that would keep each tetrahedron from expanding,
    // E alpha dT / (1 - 2 nu) in MPa at its four corners. The caller adds its forces (fea_add_held_heat) to the
    // nodal forces; the solver takes it off the stress of the movement. Empty without heat.
    std::vector<double> held_heat_mpa;
};

// Explicit opt-in only; direct solver selection/defaults are unchanged.
// ICCG supports linear elasticity (including unilateral penalty contact), not plasticity.
// The preconditioner is the coarser model of two_level.h, which needs far fewer steps than an
// incomplete Cholesky factor. That one is the fallback.
// True relative residual tolerance is 1e-10, or where larger the rounding floor of
// evaluating K*u in double (eps*|| |K||u| ||/||f||), which no double-precision
// solution can beat; a solve accepted there reports that floor
// (accepted_at_rounding_floor). The per-linear-solve
// budget defaults to 10000 iterations; CHUDWARE_FEA_ICCG_MAX_ITERATIONS accepts
// 1..1000000. Reports always contain the actual limit and all active-set solves.
bool fea_static_uses_iccg();

// While alive, fea_static_* calls made on this thread solve with ICCG as if
// CHUDWARE_FEA_SOLVER=iccg were set: fea_run's fallback when the direct
// factorization would not fit the memory budget. With a direct solver behind it, a lower
// limit of steps per linear solve gives up early.
class FeaIterativeSolverScope {
public:
    explicit FeaIterativeSolverScope(int iteration_limit = 10000);
    ~FeaIterativeSolverScope();
    FeaIterativeSolverScope(const FeaIterativeSolverScope&) = delete;
    FeaIterativeSolverScope& operator=(const FeaIterativeSolverScope&) = delete;

private:
    bool previous_;
    int previous_limit_;
};

// Storage bound of an ICCG solve on a mesh of this size, before any solver
// allocation, from its node adjacency (fea_node_pairs) with every node free. Excludes
// the resident process. The kernel re-admits on the pattern it actually builds. It also covers
// the groups of two_level.h, whose factor takes at most as much as the stiffness matrix.
uint64_t fea_iccg_storage_bytes(uint64_t n_nodes, uint64_t n_elems, uint64_t node_pairs);

// The same for ten-node tets with their two-level preconditioner (two_level.h), which factors
// the corner nodes only. `extra_pairs` are couplings outside the elements. 0 when the mesh is
// malformed or the factor cannot be sized.
uint64_t fea_two_level_storage_bytes(const std::vector<int>& tets, uint64_t n_nodes, uint64_t node_pairs,
                                     const std::vector<std::array<int, 2>>& extra_pairs = {});

// Distinct node pairs (i < j) that share an element: the off-diagonal 3x3 blocks of the
// stiffness. 0 when the mesh is malformed or the count cannot be allocated.
uint64_t fea_node_pairs(const std::vector<int>& elements, int nodes_per_elem,
                        uint64_t n_nodes);

// Storage forecast of a direct solve on THIS mesh, from a symbolic analysis of its node
// graph by the factorization this build runs (CHOLMOD with its METIS ordering when
// SuiteSparse is compiled in, else the in-tree supernodal LLT): the factor that ordering
// would fill, the update matrices the in-tree solver holds beside it, plus the assembled
// and reduced stiffness and the per-node vectors.
// `extra_pairs` are the node pairs coupled by something other than an element (bond
// ties, contact candidates). They belong to the factored graph and can dominate its
// fill: on a 422k tet4 pin-in-bore study, 4185 contact candidates doubled the in-tree
// factor (0.81 GB forecast without them, 1.59 GB resident), and with its updates the
// solve peaked at 3.35 GB against a 1.59 GB forecast.
// Excludes the resident process. The element-count model is calibrated on a solid box
// and so charges a thin plate or shell-like part the 3-D fill it never has; this one
// sees the actual graph. On a 2 mm tet10 L-bracket (205k elements) the element model
// said 11.6 GB, this forecast plus the resident process about 7.5 GB, and the direct
// solve measured a 6.3 GB peak.
// 0 when the analysis cannot run (empty or malformed mesh, allocation failure).
uint64_t fea_direct_storage_bytes(const std::vector<int>& elements, int nodes_per_elem,
                                  uint64_t n_nodes,
                                  const std::vector<std::array<int, 2>>& extra_pairs = {});

struct FeaLinearSolveStep {
    int iterations = 0;
    double relative_residual = 0.0;  // independently evaluated ||K*u-rhs|| / ||rhs||
    double attained_floor = 0.0;     // >0: accepted at this rounding floor, above tolerance
    bool converged = false;
};

struct FeaIterativeReport {
    double tolerance = 1e-10;
    int iteration_limit = 0;  // per linear solve, not per contact study
    uint64_t total_iterations = 0;
    // One entry per attempted linear solve, in active-set order for contact.
    std::vector<FeaLinearSolveStep> solves;
    uint64_t projected_peak_bytes = 0;  // latest admission's storage bound, NOT measured peak
    uint64_t maximum_projected_peak_bytes = 0;  // largest bound across admission stages
    uint64_t resident_at_admission_bytes = 0;  // measured process RSS, includes mesh
    uint64_t free_dofs = 0;
    uint64_t stored_nonzeros = 0;
    std::string admission_stage;
};

struct SteadyLoad;  // load_stiffness.h

struct FeaStaticResult {
    // With `pressed`: the load factor at which the part buckles, infinity where that is far off. Empty when it was not found.
    std::optional<double> buckles_at;
    bool buckles_without_sliding = false;  // a part lies loose, and `buckles_at` takes it not to slide
    std::optional<double> buckles_reversed;  // the same for the load the other way round, with SteadyLoad::reverses
    std::optional<double> buckles_without_friction;  // the same, should the parts slide freely where they touch. Only with friction and no bolts
    bool buckles_before_touching = false;  // buckles_at is that of the parts as they stand before the first gap closes, and they get there first
    // With `pressed`: what the movement of the part does to how it carries the load. Empty when it was not found.
    std::optional<LargeMovement> large;
    // What the fields of the same names below are with that movement. Only where large->solved and the metal stays elastic.
    struct LargeStress {
        std::vector<double> von_mises, factor_of_safety;
        std::array<std::vector<double>, 6> stress;  // xx, yy, zz, xy, yz, xz
    };
    std::optional<LargeStress> large_stress;
    bool large_unknown = false;  // a gap closes or opens under the load, and the balance of the part that moves did not settle
    std::vector<double> displacement;    // n*3, row-major (node i -> [3i,3i+1,3i+2]) mm
    std::vector<double> disp_magnitude;  // n,  ||u|| per node, mm
    std::vector<double> von_mises;       // n,  node-averaged von Mises stress, MPa
    // For each of FeaContactOptions::change_from: n, the same of the difference in stress.
    std::vector<std::vector<double>> von_mises_change;
    // With FeaContactOptions::stress_rate: node-averaged stress (xx, yy, zz, xy, yz, xz) per load, while the
    // places that touch stay the same. `stress_rate_start` is the same at the start of the load, where only
    // those without a gap touch. It is empty when a part then has nothing to hold it.
    std::array<std::vector<double>, 6> stress_rate, stress_rate_start;
    // What tight bolts press on the metal between head and nut (xx, yy, zz, xy, yz, xz; pressure counts as positive),
    // where the pressure under the head stays within its limit. LoadState::squeeze says what for. Empty without.
    std::array<std::vector<double>, 6> bolt_squeeze;
    // Scalar mode: yield / node-averaged von Mises. Table mode: minimum incident
    // element factor of safety. Values are clamped to [0,15]; zero stress gives 15.
    std::vector<double> factor_of_safety;
    // Peak recovered nodal von Mises within each element, before inter-element
    // averaging, and that element's own yield divided by this peak (clamped [0,15]).
    // n, MPa: how much the elements around a node differ from their average stress there (root mean square of the
    // von Mises stress of the difference). It vanishes as the mesh gets finer. NaN between two materials, where the
    // stress really jumps.
    std::vector<double> stress_scatter;
    std::vector<double> element_von_mises;
    std::vector<double> element_factor_of_safety;

    // Additive stress fields (all length n_nodes, node-averaged, MPa). These are
    // computed from the SAME averaged stress tensor as von_mises and never alter the
    // existing von_mises/disp numerics (parity-safe).
    std::vector<double> principal1;   // max principal stress per node (MPa)
    std::vector<double> principal3;   // min principal stress per node (MPa)
    std::vector<double> max_shear;    // (p1 - p3)/2 per node (MPa)
    std::vector<double> stress_xx;    // node-averaged normal stress sx (MPa)
    std::vector<double> stress_yy;    // node-averaged normal stress sy (MPa)
    std::vector<double> stress_zz;    // node-averaged normal stress sz (MPa)
    std::vector<double> stress_xy;    // node-averaged shear stress txy (MPa)
    std::vector<double> stress_yz;    // node-averaged shear stress tyz (MPa)
    std::vector<double> stress_xz;    // node-averaged shear stress txz (MPa)

    double max_von_mises_mpa = 0.0;
    double max_disp_mm = 0.0;
    double min_fos = 0.0;
    double max_principal_mpa = 0.0;   // max over nodes of principal1
    double min_principal_mpa = 0.0;   // min over nodes of principal3
    double max_shear_mpa = 0.0;       // max over nodes of max_shear

    // ── What the summary scalars above are a reduction OF ────────────────────
    // max_von_mises_mpa / min_fos / the principal+shear extrema are NOT the
    // extrema of the nodal arrays: stress at an ideal fully-fixed boundary is a
    // discretization singularity, so nodes inside two element rings of a fixed
    // node are excluded from the reduction (see fea_static.cpp). That exclusion
    // is a decision, not a measurement, so it is reported rather than implied:
    //   summary_node[i] == 1  -> node i fed the summary scalars
    //   summary_node[i] == 0  -> node i is inside the fixture ring or under a weld bead
    // The array is length n_nodes and all-ones when the model has no fixed nodes
    // or when the ring would consume the whole mesh (the documented fallback).
    // A reader can therefore re-derive max_von_mises_mpa from von_mises and this
    // mask, byte for byte, and max_von_mises_raw_mpa is the same reduction with
    // no mask at all — the two together are the evidence.
    // In material-table mode min_fos instead reduces element_factor_of_safety over
    // elements incident to any selected node; min_fos_raw reduces all elements.
    std::vector<std::uint8_t> summary_node;
    double max_von_mises_raw_mpa = 0.0;  // max over ALL nodes of von_mises, MPa
    double min_fos_raw = 0.0;            // unmasked minimum factor of safety (clamped 0..15)
    int summary_excluded_nodes = 0;      // count of summary_node[i] == 0, but for the nodes of a material with directions
    // 1 at the nodes of a material with directions, which no scalar here counts, not even a raw one. Empty when there is
    // none, or nothing else.
    std::vector<std::uint8_t> unjudged;
    int max_von_mises_raw_node = -1;     // WHERE the unmasked peak is (node index)
    int n_dof = 0;
    int n_nodes = 0;
    int n_elems = 0;

    // Support reactions (the equilibrium half of a run's evidence packet).
    // f_int = K u is re-formed on the elements that touch a constrained node, so
    // reaction_force_n is the resultant the supports carry, applied_force_n the
    // resultant the loads impose, the moments are taken about the global origin
    // (N·mm, coordinates being mm), and equilibrium_error_pct is the residual
    // |R+F| / max(sum of nodal |f|, 1e-9) * 100 — the sum, not the net force, because
    // a pressurised bore pushes hard with no net force. Zero for an exactly solved system,
    // so a non-trivial value is a solver/conditioning warning, not physics.
    std::array<double, 3> applied_force_n{0.0, 0.0, 0.0};
    std::array<double, 3> reaction_force_n{0.0, 0.0, 0.0};
    std::array<double, 3> applied_moment_nmm{0.0, 0.0, 0.0};
    std::array<double, 3> reaction_moment_nmm{0.0, 0.0, 0.0};
    std::vector<int> held_dofs;      // 3 * node + axis, what the supports hold
    std::vector<double> held_force;  // and the force of each on the part, N
    double equilibrium_error_pct = 0.0;
    // The same balance for moments: |M_R + M_F| over the applied moment about the
    // supports' centre (or over 1% of force x model size when the load passes through
    // it). Joints between bodies can lose moment while the forces balance exactly.
    double moment_error_pct = 0.0;
    bool ok = false;
    std::string error;  // non-empty when ok==false

    // Which factorization actually produced this answer — "CholmodSupernodalLLT"
    // with SuiteSparse, "SupernodalLLT" (the in-tree one) without it,
    // "BlockLDLT(AMD)" for large node-blocked contact with LDLT selected,
    // "SimplicialLDLT(AMD)" for general LDLT, "SparseLU(COLAMD)" when only partial
    // pivoting could carry it; CHUDWARE_FEA_SOLVER forces a specific one. fea_run
    // surfaces it as provenance.solver and as a solver_notes line, so a result
    // always says how it was computed.
    std::string solver;
    FeaIterativeReport iterative;
    // Milliseconds this solve spent queued behind another heavy solve on the
    // process-wide solve gate (0 = it started immediately). Reported so a slow run
    // that was merely waiting is not mistaken for a slow solve.
    double solve_wait_ms = 0.0;
    // Non-empty when the strict Cholesky rejected the reduced stiffness as NOT
    // positive definite. That matrix is SPD by construction for a well-posed
    // linear-elastic model (a sum of PSD element matrices with the Dirichlet rows
    // eliminated), so a rejection is a statement about the MODEL: it carries a
    // (near-)zero-stiffness mode, and these fields are not trustworthy even though a
    // fallback factorization returned finite numbers and the equilibrium residual
    // came out small. Surfaced as a solver_notes line; ok stays true, because the
    // field is still the most useful thing to look at while diagnosing the mesh.
    // ICCG also reports that convergence cannot certify SPD or rule out unexcited
    // rigid modes; it never pretends a shifted incomplete factor is an SPD test.
    std::string conditioning_warning;
    // Nodes eliminated because no element, bond tie or contact pair references them:
    // their rows in the reduced system are exactly zero, so keeping them free makes
    // the matrix singular however it is factored. Eliminating them is exact — nothing
    // couples them — and normally this is 0; a mesh repaired by dissolving hanging
    // elements can leave a few behind, because node numbering has to stay 1:1 with
    // the mesher's own mesh. A LOAD on such a node refuses instead of being dropped.
    int unreferenced_nodes_pinned = 0;

    // Prepared-system (factor) cache observability. factor_cache_hit means this solve
    // reused the reduced DOF map + assembled K + numeric factorization and only
    // re-solved the RHS (load-only repeat). Always false for tet4 and ICCG.
    bool factor_cache_hit = false;

    // ── Elastic-plastic state (empty unless FeaPlasticity::enabled) ──────────
    // Equivalent (accumulated) plastic strain per node, dimensionless: the node
    // average of the Gauss-point state variable the radial return integrates. 0
    // everywhere the material stayed elastic, and the field the VTU exports as
    // `equivalent_plastic_strain`. The peak reported in FeaPlasticReport is taken
    // over GAUSS POINTS, not over this averaged field, so it is the real maximum
    // of the state variable rather than a smoothed one.
    std::vector<double> equivalent_plastic_strain;
    // Movement that stays once the load is taken off (n*3, mm), empty unless
    // FeaPlasticReport::permanent_disp_mm is known.
    std::vector<double> permanent_displacement;
};

// Shared evidence serialization for both native static result entry points.
nlohmann::json fea_iterative_report_json(const FeaStaticResult& result);

// Factor-cache counters (tet10/hex8 prepared-system reuse). Thread-safe.
struct FeaFactorCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t stores = 0;
    uint64_t evictions = 0;
    uint64_t resident_bytes = 0;
};
FeaFactorCacheStats fea_factor_cache_stats();
void fea_factor_cache_reset_stats();
void fea_factor_cache_clear();

// Solve a linear-static problem on a tet OR hex mesh (4-, 10-, or 8-node elements).
//   points         : n*3 flat node coordinates (mm)
//   tets           : m*K flat node indices (0-based), K = nodes_per_elem
//   E_mpa, nu      : isotropic material (Young's modulus MPa, Poisson ratio)
//   yield_mpa      : yield strength for the factor-of-safety summary
//   fixed_nodes    : node indices held at zero displacement (all 3 DOFs)
//   roller_dofs    : extra single DOFs held at zero, as flat
//                    indices node*3 + axis — a roller / symmetry-plane support that
//                    lets the node slide along the other axes. Default empty.
//   nodal_forces   : n*3 flat applied nodal force vector (N); same length as points
//   nodes_per_elem : 4 (tet4, parity path), 10 (tet10), or 8 (hex8, structured grid)
//
// Penalty tie between two mesh nodes (bonded contact, also across a small assembly gap). Springs
// to a FIXED node ground the free side (correct penalty behaviour). Used by fea_run to
// bond disconnected mesh components (an imported assembly whose parts have design
// clearances) so the load path crosses the joints instead of the system going singular.
// A tie to a point INSIDE an element is a set of these springs, some with k < 0
// (BondTies in fea_contact.h), and glued faces make a set too; the set as a whole is symmetric and
// positive semi-definite.
struct BondSpring {
    int a = 0;
    int b = 0;
    // N/mm, row by row: the force on a is k (u_b - u_a), the one on b is k transposed (u_a - u_b).
    std::array<double, 9> k{};

    BondSpring() = default;
    BondSpring(int from, int to, double every_way)
        : a(from), b(to), k{every_way, 0.0, 0.0, 0.0, every_way, 0.0, 0.0, 0.0, every_way} {}

    bool same_every_way() const {
        return k[0] == k[4] && k[0] == k[8] && k[1] == 0.0 && k[2] == 0.0 && k[3] == 0.0 && k[5] == 0.0 &&
               k[6] == 0.0 && k[7] == 0.0;
    }
    bool valid() const {
        double sum = 0.0;
        for (const double x : k) sum += std::abs(x);
        return std::isfinite(sum) && sum > 0.0;
    }
    // Calls add(node, axis, other node, other axis, stiffness) for each entry of the stiffness matrix.
    template <class Add>
    void stiffness(const Add& add) const {
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) {
                const double x = k[static_cast<std::size_t>(3 * r + c)];
                if (x == 0.0) continue;
                add(a, r, a, c, x);
                add(b, c, b, r, x);
                add(a, r, b, c, -x);
                add(b, c, a, r, -x);
            }
    }
};

// A bolt (or stud) as the solver sees it: a force between two seats, each the mean motion of
// its patch of nodes (RemotePoint). With e = sum(row_i . u_i) for each of its six rows:
//
//   tension = preload_n + force_n + k_axial * e_axial,   side force = k_side * e_side
//   moment in the middle = k_bend * e_bend,              torque = k_twist * e_twist
//
// The side rows compare the seats at the middle of the bolt, where bending alone moves neither, so together these are
// a beam clamped at both seats.
//
// Tightening is preload_n alone, with k_axial = 0 (the wrench holds the force while the parts
// squash); in service k_axial is the real stiffness and force_n the offset that reproduces the
// tightened state. The rows are built self-equilibrating (fea_bolts.cpp), so a bolt adds no net
// force or moment to the model. They may skip nodes of a finely meshed seat, because each node
// there couples to every other. The preload has no such cost and goes to all of them.
struct BoltRows {
    std::vector<int> nodes;
    std::array<std::vector<std::array<double, 3>>, 6> rows;  // axial, side, side, bend, bend, twist; per node
};
struct FeaBolt : BoltRows {
    // The same for an even sample of the nodes, where there are too many to couple each with every other in the matrix. The
    // solver makes up for what the sample leaves out.
    BoltRows few;
    const BoltRows& in_matrix() const { return few.nodes.empty() ? *this : few; }
    std::vector<int> seat_nodes;
    std::vector<std::array<double, 3>> seat_pull;  // axial, per seat node
    double preload_n = 0.0, force_n = 0.0;
    double k_axial = 0.0, k_side = 0.0;   // N/mm
    double k_bend = 0.0, k_twist = 0.0;   // N mm per radian
    double seat_area = 0.0;              // mm^2 of part under the head or nut, the smaller one
    double ultimate_over_yield = 1.0;    // of the part under it; 1 when the ultimate is not known
    // The k_axial of the next solve, 0 without one. This solve does not hold with it, but factors the matrix that has it
    // and takes it out of every answer, so that the next one finds its matrix factored (FeaContactOptions::kept).
    double k_axial_next = 0.0;

    double stiffness(std::size_t row) const { return row == 0 ? k_axial : row < 3 ? k_side : row < 5 ? k_bend : k_twist; }

    double stretch(const std::vector<double>& u, int row) const {
        double e = 0.0;
        for (std::size_t i = 0; i < nodes.size(); ++i)
            for (std::size_t c = 0; c < 3; ++c)
                e += rows[static_cast<std::size_t>(row)][i][c] *
                     u[static_cast<std::size_t>(nodes[i]) * 3 + c];
        return e;
    }
};

// A spring between many nodes: it pulls k times the sum of `row`, weight times the movement of one degree of freedom
// (3 * node + axis) each.
struct RowSpring {
    std::vector<std::pair<int, double>> row;
    double k = 0.0;  // N/mm
};

// ── Unilateral (compression-only) contact ────────────────────────────────────────
// A ContactSpring is a point where two mesh components can press on each other. Unlike BondSpring
// (which glues all 3 DOFs unconditionally, in tension as well as compression) it acts along ONE
// direction and only while the two are pressed together:
//
//   gap(u) = gap0_mm + normal · (u_b - u_a)      (>0 separated, <0 penetrating)
//
// a and b are surface nodes, one on each body. fea_contact_candidates puts the springs at points
// inside the mesh faces, so that together they add up to a pressure. `opening` then replaces
// u_b - u_a by the sum of weight·u(node) over the nodes of both faces, and a and b only name the
// nodes nearest to it. The weights sum to zero.
//
// While the pair is ACTIVE the penalty energy is 0.5·k·gap², whose stiffness is
// k·(n nᵀ) on the (a,b) block and whose constant part k·gap0 enters the right-hand
// side. The active-set loop releases tensile pairs and re-seats penetrating pairs
// with mesh/load-scaled hysteresis (FeaContactReport). The result is accepted only when the
// pull of the active pairs and the missing push of the overlapping inactive ones add up to
// at most 0.01 % of the load, or of all pushes where those are larger.
// Where that loop STARTS is FeaContactOptions::seat_tolerance_mm: only pairs the mesh
// cannot tell from touching begin active, so the first iterate is the applied load
// acting on the seated arc instead of thousands of open pairs being dragged shut.
//
// A frictionless normal-only pair leaves the tangential rigid-body modes of a seated
// part free (a box on a box can slide sideways under a purely vertical load), which is
// physically true and numerically singular. Active pairs therefore also carry a small
// tangential stiffness k·tangential_stabilization·(I - n nᵀ). It is a numerical
// stabilizer, NOT friction: fea_static_solve_contact reports the fraction of the
// contact resultant it carries so a run where it became load-bearing is visible
// instead of silently reported as a frictionless answer.
//
// `friction` above zero replaces that stabilizer by Coulomb friction (fea_friction.h): the pair
// resists sideways with the stiffness k until the force reaches friction times the push, then
// slides at that force. With friction on any pair the whole study is solved that way, and pairs
// without it slide freely. The load is taken to grow from zero in proportion, once.
struct ContactSpring {
    int a = 0;                              // surface node on body A, at the point or nearest to it
    int b = 0;                              // the same on body B
    double k = 0.0;                         // normal penalty stiffness, N/mm
    double gap0_mm = 0.0;                   // initial signed gap along `normal`, mm
    std::array<double, 3> normal{0.0, 0.0, 1.0};  // unit, outward from A toward B
    double area_mm2 = 0.0;                  // share of the touching faces it stands for, mm^2
    double h_mm = 0.0;                      // element size of the coarser side here, mm
    int group = 0;                          // body-pair id for aggregate reporting
    double friction = 0.0;                  // Coulomb coefficient, 0 = slides freely
    std::vector<std::pair<int, double>> opening;  // empty: u_b - u_a
    std::optional<std::array<double, 3>> at;  // where the push acts; empty: node a
    // Direction of the push on the CAD face, for judging whether contact can hold the part.
    std::optional<std::array<double, 3>> support;  // empty: `normal`; zero: no push here
};

// The surface nodes that touching points lie at, on the body with more of them.
class TouchedNodes {
public:
    void add(int a, int b, const std::vector<std::pair<int, double>>& opening) {
        nearest_[0].insert(a);
        nearest_[1].insert(b);
        // The node in the middle of an edge is never the nearest one. It counts where both ends do. The
        // nodes of a face come corners first, and those of body B before those of body A.
        if (opening.size() == 12)
            for (std::size_t side = 0; side < 2; ++side)
                for (std::size_t k = 0; k < 3; ++k) {
                    const auto node = [&](std::size_t i) { return opening[6 * (1 - side) + i].first; };
                    edges_[side][node(3 + k)] = {node(k), node((k + 1) % 3)};
                }
    }
    int count() const {
        std::size_t most = 0;
        for (std::size_t side = 0; side < 2; ++side) {
            std::size_t n = nearest_[side].size();
            for (const auto& [middle, ends] : edges_[side])
                n += !nearest_[side].count(middle) && nearest_[side].count(ends[0]) && nearest_[side].count(ends[1]);
            most = std::max(most, n);
        }
        return static_cast<int>(most);
    }

private:
    std::array<std::set<int>, 2> nearest_;
    std::array<std::map<int, std::array<int, 2>>, 2> edges_;  // middle node: its ends
};

// Appends every pair of nodes the spring couples.
void append_couplings(const ContactSpring& spring, std::vector<std::array<int, 2>>& out);

// What friction does at one contact spring.
struct ContactFriction {
    std::array<double, 3> force_n{0.0, 0.0, 0.0};  // sideways, from body A on body B
    double push_n = 0.0;                           // 0: not touching, so no friction either
    bool slides = false;                           // false while it touches: it sticks
    double slip_mm = 0.0;                          // how far it has slid
};

// A solved frictional state another load moves on from (a bolted joint: tightened, then loaded).
struct FeaFrictionStart {
    std::vector<double> displacement;        // empty: from rest
    std::vector<ContactFriction> friction;   // one per contact spring
};

// Per-body-pair contact aggregate. force_n is the resultant body A pushes onto body B
// (compression only, so it always opposes penetration); contact_force_n is its
// magnitude. max_contact_pressure_mpa is the peak of force over area, a slope fitted over
// 0.75 of an element of the coarser side. It is 0.0 when no active pair carried an area.
// contact_area_mm2 is the summed area of the ACTIVE pairs: the contact
// patch this resultant is spread over, so contact_force_n / contact_area_mm2 is a
// mean contact pressure. It is 0.0 when nothing is pressed together, and a patch of
// one or two pairs is a point load rather than a pressure — see ContactResolution in
// fea_contact.h, which is what decides whether that division means anything.
struct FeaContactGroup {
    int group = 0;
    int candidate_pairs = 0;
    int active_pairs = 0;
    std::array<double, 3> force_n{0.0, 0.0, 0.0};
    double contact_force_n = 0.0;
    double contact_area_mm2 = 0.0;
    double max_contact_pressure_mpa = 0.0;
    // About the share that the reported peak lacks. Inside a face: how it falls when averaged over twice the area. At its
    // rim: what the pressure changes over 0.4 of an element.
    double peak_pressure_loss = 0.0;
    double max_penetration_mm = 0.0;
    // Friction only (FeaContactReport::friction). `friction_force_n` is the resultant A puts on B,
    // `friction_limit_n` the sum of friction x push over the touching pairs, and `sliding_share`
    // how much of that limit is in use against sliding as one piece: 1 = the interface slides,
    // -1 = the shape of the faces lets it slide nowhere (sliding_share in fea_friction.h).
    std::array<double, 3> friction_force_n{0.0, 0.0, 0.0};
    double friction_limit_n = 0.0;
    double sliding_share = 0.0;
    int sticking_pairs = 0;
    int sliding_pairs = 0;
    double max_slip_mm = 0.0;
};

struct FeaContactReport {
    int candidate_pairs = 0;
    int active_pairs = 0;
    int active_nodes = 0;  // surface nodes the active pairs lie at, on the body with more of them
    int contact_iterations = 0;
    int cycles_broken = 0;
    bool matrix_was_factored = false;  // by the solve before (FeaContactOptions::kept)
    double hysteresis_tol_g_mm = 0.0;
    double hysteresis_tol_f_n = 0.0;
    // false = the active set was still changing when max_iterations ran out. The
    // displacement/stress fields are then the LAST iterate, not a converged solution.
    bool converged = false;
    double tangential_stabilization = 0.0;
    // |tangential resultant| / |normal resultant| over the active set. Near zero means
    // the stabilizer only removed the rigid-body nullspace; a large value means the
    // model needs a real tangential fixture.
    double tangential_force_fraction = 0.0;
    // The statics check for tipping was too large or did not settle, so it refused nothing.
    bool tipping_unchecked = false;
    // Bolted faces only, one entry per spring: 1 = it kept opening and closing at the rim of the
    // clamped zone, so it presses too lightly to grip and was left to slide.
    std::vector<char> slides;
    // Largest motion left out of `displacement` because no contact resists it: a pin that slides
    // or spins in its bore, a plate that swings on its pin. It strains nothing.
    double free_motion_mm = 0.0;
    std::vector<FeaContactGroup> groups;
    // Friction only, one per spring; empty when no pair has friction.
    std::vector<ContactFriction> friction;
    double friction_unbalanced_n = 0.0;  // what the friction law leaves out of balance ...
    double friction_allowed_n = 0.0;     // ... and the most that was accepted
    // One node of every part that contact and friction cannot hold against the load.
    std::vector<int> loose_parts;
};

// The factorization that one contact solve leaves to the next, where only the contact between the parts differs.
struct FeaKeptFactor;
std::shared_ptr<FeaKeptFactor> make_kept_factor();

struct FeaContactOptions {
    int max_iterations = 100;  // a thin lid on two bolts took 33
    // At 1e-4 it held up to 0.8 % of the load of a sound pin on a coarse mesh, close to the
    // 2.4 % left over on a plate pushed off its pin. The first falls with this value, the
    // second does not, so a small value is what tells a held part from a loose one.
    double tangential_stabilization = 1e-5;
    // Where the active set STARTS: the widest initial gap (mm) a candidate may have
    // and still begin the loop ACTIVE. Negative (the default) means the loop has no
    // seat rule of its own and every candidate starts active.
    //
    // It matters because an active pair whose gap0 > 0 carries k·gap0 of TENSION on
    // the first right-hand side — that is the mechanism by which a part held only by
    // contact travels into its seat, and it is also how a wide candidate set
    // destroys a solve: on the live keyway all 11989 candidates (gaps 0 … 0.4 mm)
    // started active, the first iterate was dominated by thousands of pairs being
    // dragged shut rather than by the 1500 N load, and the surviving active set was
    // round-off luck — 8, then 12, then 13, then 2 pairs across identical runs.
    // fea_run passes ContactCandidateSet::seat_limit_mm here (fea_contact.h), which
    // is the gap the MESH cannot tell from touching.
    double seat_tolerance_mm = -1.0;
    // Measured candidate-interface element size; zero uses the median sqrt of
    // positive pair tributary areas for callers supplying springs without a mesh probe.
    double interface_h_mm = 0.0;
    // Nodes under a weld bead, where the weld ties the parts. Like an ideal fixture the ties make a
    // peak that grows as the mesh gets finer, so the summary leaves these nodes out too.
    std::vector<int> weld_nodes;
    // The movement under other loads (n*3 each), to report the stress of the difference. Elastic studies only.
    std::vector<std::vector<double>> change_from;
    // Also report how the stress goes on when the load grows. Not with friction.
    bool stress_rate = false;
    // With stress_rate or plasticity: also look for the load factor at which the parts buckle, FeaStaticResult::buckles_at. With plasticity
    // it is that of metal that does not yield.
    const SteadyLoad* pressed = nullptr;
    // n*3: how the bolts moved the parts before the load came, if there are any. The gaps they closed are none to the load.
    std::vector<double> tightened_mm;
    FeaFrictionStart friction_start;
    // Which springs touched in an earlier solve of the same parts, one per spring: a guess to start from that only saves
    // rounds. Not with friction.
    std::vector<char> touching_start;
    // Filled by a solve with FeaBolt::k_axial_next, used up by the next one if its matrix is the same.
    std::shared_ptr<FeaKeptFactor> kept;
};

// ── Small-strain J2 (von Mises) plasticity with isotropic hardening ─────────────
// A frictionless linear-elastic contact cannot redistribute: on a rover hinge
// saddle 1446 N funnelled through 12 node pairs on a sharp edge and the mean
// bearing stress came out at 450 MPa against a 276 MPa yield, which is not a
// result — it is the answer to a question about a material that does not exist.
// An elastic-plastic law lets the edge yield, so the bearing patch GROWS until the
// load fits inside the flow stress, which is what the steel actually does.
//
// The law is the standard one: von Mises yield surface, associated flow, linear
// isotropic hardening
//
//   sigma_y(eq_plastic_strain) = yield_mpa + hardening_mpa * eq_plastic_strain
//
// integrated by radial return at every Gauss point with the consistent (algorithmic)
// tangent, under an incremental Newton-Raphson load-stepping loop. hardening_mpa is
// the rise of stress per plastic strain in MPa (0 = perfectly plastic, a flat plateau); it is
// H in the bilinear law, not the ratio H/E.
//
// Validity: SMALL strain. The mesh is never updated, so the answer is a
// small-strain plasticity answer; past a few percent of plastic strain the geometry
// change matters and fea_run emits a warning saying so.
struct FeaPlasticity {
    bool enabled = false;
    // Initial yield stress (MPa). 0 means "use the study's yield_mpa". This scalar
    // override is ignored when FeaMaterials supplies per-element yield strengths.
    double yield_mpa = 0.0;
    // Linear isotropic hardening H, stress per plastic strain (MPa). 0 = perfectly plastic.
    double hardening_mpa = 0.0;
    // Equal load increments the full load is applied in. A non-converging increment
    // is retried at half the step (down to 1/32 of the requested increment), so this
    // is the starting ladder, not a hard schedule.
    int max_increments = 10;
    // Newton convergence tolerance on ||residual|| / ||applied load|| (relative).
    double tol = 1e-3;
    // Stop once the collapse load is known, when that is more than the load.
    bool only_collapse = false;
};

// What the plastic integration did, as evidence rather than as a footnote.
struct FeaPlasticReport {
    bool enabled = false;
    // Load increments that CONVERGED (adaptive substeps included, so this can
    // exceed FeaPlasticity::max_increments).
    int increments = 0;
    int newton_iterations_total = 0;
    // true only when the FULL applied load was reached with every increment
    // converged. false means the structure stopped carrying load at
    // `load_fraction` — a collapse mechanism, not a solver preference.
    bool converged = false;
    // Fraction of the applied load the last converged increment carried (1.0 on a
    // converged run). Without it a partial result is uninterpretable, so it is
    // reported even on the refusal.
    double load_fraction = 0.0;
    // The part collapses once all its loads are this many times as large. Negative when it is not
    // known: on other elements than tet10, where the loads never level off, and with hardening,
    // which leaves no such load.
    double collapse_factor = -1.0;
    // What each element takes up in the last movement before it collapses (N mm). Empty when that load is not known.
    std::vector<double> flow_work;
    double max_equivalent_plastic_strain = 0.0;
    // Integration volume whose Gauss point has yielded (mm^3), and its share of the
    // model volume.
    double plastic_volume_mm3 = 0.0;
    double plastic_fraction = 0.0;
    int yielded_nodes = 0;
    // The largest movement that stays once the whole load is taken off (mm): the movement under
    // load less that of the same part had it stayed elastic. Negative when it is not known: with
    // contact, which need not open the way it closed, and on a refusal.
    double permanent_disp_mm = -1.0;
    // false when taking the load off would make the metal yield again the other way. The
    // permanent movement is then an estimate.
    bool unloads_elastically = true;
};

// nodes_per_elem==4 uses the analytical tet4 strain-displacement operator UNCHANGED
// (byte-for-byte parity with the prior solver / the Python oracle). ==10 uses an
// isoparametric quadratic tet (4-point Gauss); ==8 uses an isoparametric trilinear
// hexahedron (2x2x2 Gauss) for structured/symmetric meshes of prismatic parts. Each is a
// SEPARATE code path; default 4 keeps every existing caller on the parity path.
// bond_springs (default empty = every existing caller unchanged, parity preserved)
// appends penalty-tie stiffness AFTER element assembly.
// materials overrides the scalar E_mpa/nu/yield_mpa when its table is non-empty.
// All table entries require finite E>0, -1<nu<0.5 and yield>0; at most 65536 entries.
// Heterogeneous solves bypass the prepared-system cache.
// `pressed` is the same load as `nodal_forces`, with where it comes from. With it the result also says at which multiple of the load the part
// buckles (ten-node tets only).
// Never throws: a degenerate/unsolvable model returns ok=false with an error string.
FeaStaticResult fea_static_solve(const std::vector<double>& points,
                                 const std::vector<int>& tets, double E_mpa, double nu,
                                 double yield_mpa, const std::vector<int>& fixed_nodes,
                                 const std::vector<double>& nodal_forces,
                                 int nodes_per_elem = 4,
                                 const std::vector<BondSpring>& bond_springs = {},
                                 const SimCancelToken& cancel_token = {},
                                 const FeaMaterials& materials = {},
                                 const std::vector<int>& roller_dofs = {}, const SteadyLoad* pressed = nullptr);

// Same linear-elastic kernel, plus an ACTIVE-SET loop over `contact_springs`:
//
//   1. the pairs the mesh cannot tell from touching start ACTIVE, or every pair when those
//      leave a part floating,
//   2. solve, then evaluate gap(u) per pair. If those pairs push and no other overlaps, that is
//      the answer,
//   3. else step down the energy with the pairs that overlap, first with soft springs that get
//      stiffer from step to step, until the pairs and their gaps stay as they are,
//   4. bolted faces instead drop the pairs that pull and add those that overlap, until the set
//      repeats itself or options.max_iterations is spent.
//
// Elements are assembled ONCE: an iteration only re-appends the spring triplets to the
// cached element triplet block and re-factors. Every iteration re-checks that each mesh
// component still reaches a fixture through elements, bond ties, or ACTIVE contact; a
// part left floating because its contact fully separated returns ok=false naming that,
// never a garbage rigid-body solve. The prepared-system/factor cache is bypassed (K
// changes every iteration by construction).
//
// `report` is always written, including on failure, so a refusal still shows how many
// candidates there were and how many iterations ran.
// `bolts` clamp the bodies together (FeaBolt); they are linear, so only contact iterates.
FeaStaticResult fea_static_solve_contact(
    const std::vector<double>& points, const std::vector<int>& tets, double E_mpa,
    double nu, double yield_mpa, const std::vector<int>& fixed_nodes,
    const std::vector<double>& nodal_forces, int nodes_per_elem,
    const std::vector<BondSpring>& bond_springs,
    const std::vector<ContactSpring>& contact_springs, const FeaContactOptions& options,
    FeaContactReport& report, const SimCancelToken& cancel_token = {},
    const FeaMaterials& materials = {}, const std::vector<FeaBolt>& bolts = {},
    const std::vector<int>& roller_dofs = {});

// Same kernel with the J2 material law switched on: radial return at every Gauss
// point, a consistent tangent, and an incremental Newton-Raphson load-stepping loop
// whose every tangent solve goes down the SAME CHOLMOD/LDLT ladder (and through the
// same process-wide solve gate) as a linear solve.
//
// `contact_springs` may be empty (plastic statics) or not (plastic contact), and
// when it is not, the active-set loop runs INSIDE each load increment: contact state
// and plastic state are both updated per increment, which is the only ordering that
// can grow a bearing patch as the edge under it yields.
//
// An increment that will not converge is retried at half the load step; when even
// the smallest step fails the result is a REFUSAL naming the load fraction reached
// (`plastic_report.load_fraction`), never a last-iterate stress field. Both reports
// are always written, including on failure.
FeaStaticResult fea_static_solve_plastic(
    const std::vector<double>& points, const std::vector<int>& tets, double E_mpa,
    double nu, double yield_mpa, const std::vector<int>& fixed_nodes,
    const std::vector<double>& nodal_forces, int nodes_per_elem,
    const std::vector<BondSpring>& bond_springs,
    const std::vector<ContactSpring>& contact_springs, const FeaContactOptions& options,
    const FeaPlasticity& plasticity, FeaContactReport& contact_report,
    FeaPlasticReport& plastic_report, const SimCancelToken& cancel_token = {},
    const FeaMaterials& materials = {}, const std::vector<int>& roller_dofs = {});

}  // namespace chudware::sim
