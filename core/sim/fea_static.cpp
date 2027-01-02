// Linear-static FEA solver implementation — see fea_static.h.
//
// The reduced free-free system is assembled directly into a fixed sparsity pattern
// (fixed DOFs mapped out during assembly, no triplet list), then factored down the
// SPD ladder: a supernodal LLT (CHOLMOD where SuiteSparse exists, else the in-tree
// SupernodalLLT), then Eigen SimplicialLDLT(AMD), with SparseLU kept only for the
// non-positive-pivot case that needs partial pivoting. von Mises stress is recovered
// per element from the same strain-displacement operator, in chunks, and averaged
// onto nodes.

#include "sim/fea_static.h"
#include "sim/fea_element.h"
#include "sim/first_buckling.h"
#include "sim/tet10_jacobian.h"
#include "sim/supernodal_llt.h"
#include "sim/two_level.h"

#include "prof/phases.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>


#include <Eigen/Dense>
#include <Eigen/IterativeLinearSolvers>
#include <Eigen/SparseCholesky>
#include <Eigen/SparseCore>
#include <Eigen/SparseLU>

#ifdef CHUDWARE_WITH_CHOLMOD
#include "sim/cholmod_llt.h"
#endif
#ifdef CHUDWARE_HAVE_OPENMP
#include <omp.h>
#endif

#include "sim/fea_friction.h"
#include "sim/progress.h"
#include "sim/solver_threads.h"
#include "util/resource_governor.h"

namespace chudware::sim {

namespace {
thread_local bool t_iterative_scope = false;
thread_local int t_iteration_limit = 10000;
}  // namespace

bool fea_static_uses_iccg() {
    if (t_iterative_scope) return true;
    const char* value = std::getenv("CHUDWARE_FEA_SOLVER");
    return value && std::strcmp(value, "iccg") == 0;
}

FeaIterativeSolverScope::FeaIterativeSolverScope(int iteration_limit)
    : previous_(t_iterative_scope), previous_limit_(t_iteration_limit) {
    t_iterative_scope = true;
    t_iteration_limit = iteration_limit;
}

FeaIterativeSolverScope::~FeaIterativeSolverScope() {
    t_iterative_scope = previous_;
    t_iteration_limit = previous_limit_;
}


namespace {
// Peak bytes an ICCG static solve allocates for a reduced stiffness of `nnz` stored
// entries (both triangles) and `n` free DOFs, phase by phase as Eigen's
// IncompleteCholesky<double, Lower, AMDOrdering> and the CG loop below allocate them.
// `matrix` is the assembled CSC; `solve` the largest set of allocations that coexist
// with it. Measured on the 2 mm L-bracket at 0.8 mm (205k tet10, 866k free DOFs,
// nnz 6.92e7), VmHWM over the 0.28 GB resident before the solve:
//   pattern + assembly                 +0.77 GB  (matrix: 0.83 GB)
//   analyzePattern (AMD on A + A^T)    +1.52 GB transient, i.e. 22 B per nnz
//   factorize                          +1.76 GB  (permuted full copy, then L, L_save
//                                                 and one list node per factor entry)
// for a 2.81 GB peak; CG vectors and stress recovery come in well below it. With the
// margin below, the admitted forecast over the measured peak was 1.23x on that mesh,
// 1.23x on the bracket at 0.6 mm (366k tet10: 6.04 GB vs 4.92 GB) and 1.24x / 1.21x on
// 200 x 200 x 2 mm tet4 plates of 480k / 960k elements (0.71 vs 0.58, 1.22 vs 1.01 GB).
// The previous bound charged a list link per factor entry at 44 B, a full-size
// temporary beside both factor copies and the ordering all at once: 4.88 GB here.
struct IccgStorage {
    long double matrix = 0, solve = 0;
};

IccgStorage iccg_storage(long double nnz, long double n, long double nodes,
                         long double elems) {
    IccgStorage s;
    const long double index = sizeof(int), value = sizeof(double);
    s.matrix = nnz * (value + index) + (n + 1) * index;
    const long double lower = (nnz + n) / 2;
    const long double factor = lower * (value + index) + (n + 1) * index;
    const long double ordering = 24 * nnz;               // measured 22 B/nnz
    const long double permuted = s.matrix + factor;      // twisted copy while L fills
    // L, L_save and listCol: one std::list<int> node (32 B with malloc's header) per
    // factor entry at most, as updateList pushes a column once per entry it updates.
    const long double copies = 2 * factor + lower * 32;
    const long double cg = factor + n * (16 * value + 8 * index);
    const long double recovery = nodes * (40 * value + 12 * index) + elems * 2 * value;
    s.solve = std::max({ordering, permuted, copies, cg, recovery});
    return s;
}

// The same for a two-level solve, without the factor of the corner nodes, which is asked for
// once it has been sized: K, 24 vectors (CG 7, preconditioner 8, room for the rest) and the
// assembled corner matrix, which has about an eighth of K's entries.
IccgStorage two_level_storage(long double nnz, long double n, long double nodes,
                              long double elems) {
    IccgStorage s = iccg_storage(nnz, n, nodes, elems);
    const long double recovery = nodes * (40 * sizeof(double) + 12 * sizeof(int)) + elems * 2 * sizeof(double);
    s.solve = std::max(2 * nnz + n * 24 * sizeof(double), recovery);
    return s;
}

// The margin ICCG admission keeps over the model above, which is a phase-by-phase
// bound, not a fit: unscaled it landed within 0-9% of the measured peaks (a 480k tet4
// 200 x 200 x 2 mm plate: 0.58 GB model, 0.576 GB peak), too close for allocator and
// thread-stack slack on another machine.
constexpr long double kIccgMargin = 1.2L;
}  // namespace

uint64_t fea_iccg_storage_bytes(uint64_t n_nodes, uint64_t n_elems, uint64_t node_pairs) {
    // Every node free, so an upper bound on the reduced system the kernel will build.
    const long double nodes = static_cast<long double>(n_nodes);
    const long double nnz = 9 * (2 * static_cast<long double>(node_pairs) + nodes);
    const IccgStorage s = iccg_storage(nnz, 3 * nodes, nodes,
                                       static_cast<long double>(n_elems));
    const long double total = kIccgMargin * (s.matrix + s.solve) + (40ull << 20);
    return total >= static_cast<long double>(UINT64_MAX) ? UINT64_MAX
                                                         : static_cast<uint64_t>(total);
}

#ifdef CHUDWARE_WITH_CHOLMOD
namespace {
// CHOLMOD's ordering for a system of n_free unknowns: METIS from 50k unknowns (or
// CHUDWARE_FEA_ORDER), its own default below. Shared by the factorization and by the
// direct-solve storage forecast, which must analyze what the factorization will do.
void choose_cholmod_ordering(cholmod_common& cc, int n_free) {
    const char* ord = std::getenv("CHUDWARE_FEA_ORDER");
    const std::string o = ord ? ord : (n_free >= 50000 ? "metis" : "default");
    if      (o == "metis")  { cc.nmethods = 1; cc.method[0].ordering = CHOLMOD_METIS;  cc.postorder = 1; }
    else if (o == "nesdis") { cc.nmethods = 1; cc.method[0].ordering = CHOLMOD_NESDIS; cc.postorder = 1; }
    else if (o == "amd")    { cc.nmethods = 1; cc.method[0].ordering = CHOLMOD_AMD;    cc.postorder = 1; }
}
}  // namespace
#endif

namespace {
// Lower-triangle node graph of a mesh (diagonal included), compressed by column into
// outer/rows. Two passes over the elements size each column for its pairs, duplicates
// included, so nothing beyond the final pattern is ever held per node. extra_pairs are
// node pairs coupled outside any element. False on a malformed mesh or pair, or a graph
// past int indexing.
bool node_graph(const std::vector<int>& elements, int nodes_per_elem, uint64_t n_nodes,
                std::vector<int>& outer, std::vector<int>& rows,
                const std::vector<std::array<int, 2>>& extra_pairs = {}) {
    if (nodes_per_elem <= 0 || n_nodes == 0 || n_nodes > 600000000ull ||
        elements.size() % static_cast<std::size_t>(nodes_per_elem) != 0)
        return false;
    const int nn = static_cast<int>(n_nodes);
    const std::size_t npe = static_cast<std::size_t>(nodes_per_elem);
    std::vector<int64_t> start(static_cast<std::size_t>(nn) + 1, 0);
    for (std::size_t e = 0; e < elements.size(); e += npe)
        for (std::size_t a = 0; a < npe; ++a)
            for (std::size_t b = 0; b < npe; ++b) {
                const int r = elements[e + a], c = elements[e + b];
                if (r < 0 || c < 0 || r >= nn || c >= nn) return false;
                if (r > c) ++start[static_cast<std::size_t>(c) + 1];
            }
    for (const auto& p : extra_pairs) {
        if (p[0] < 0 || p[1] < 0 || p[0] >= nn || p[1] >= nn) return false;
        if (p[0] != p[1]) ++start[static_cast<std::size_t>(std::min(p[0], p[1])) + 1];
    }
    for (int c = 0; c < nn; ++c) start[c + 1] += start[c] + 1;  // + the diagonal
    if (start[nn] > 2000000000LL) return false;
    rows.assign(static_cast<std::size_t>(start[nn]), 0);
    std::vector<int64_t> at(start.begin(), start.end() - 1);
    for (int c = 0; c < nn; ++c) rows[static_cast<std::size_t>(at[c]++)] = c;
    for (std::size_t e = 0; e < elements.size(); e += npe)
        for (std::size_t a = 0; a < npe; ++a)
            for (std::size_t b = 0; b < npe; ++b) {
                const int r = elements[e + a], c = elements[e + b];
                if (r > c) rows[static_cast<std::size_t>(at[c]++)] = r;
            }
    for (const auto& p : extra_pairs)
        if (p[0] != p[1])
            rows[static_cast<std::size_t>(at[std::min(p[0], p[1])]++)] = std::max(p[0], p[1]);
    outer.assign(static_cast<std::size_t>(nn) + 1, 0);
    int64_t kept = 0;
    for (int c = 0; c < nn; ++c) {
        auto first = rows.begin() + start[c], last = rows.begin() + start[c + 1];
        std::sort(first, last);
        last = std::unique(first, last);
        outer[c] = static_cast<int>(kept);
        kept = std::copy(first, last, rows.begin() + kept) - rows.begin();
    }
    outer[nn] = static_cast<int>(kept);
    rows.resize(static_cast<std::size_t>(kept));
    rows.shrink_to_fit();
    return true;
}
}  // namespace

uint64_t fea_node_pairs(const std::vector<int>& elements, int nodes_per_elem,
                        uint64_t n_nodes) {
    try {
        std::vector<int> outer, rows;
        if (!node_graph(elements, nodes_per_elem, n_nodes, outer, rows)) return 0;
        return static_cast<uint64_t>(rows.size()) - n_nodes;
    } catch (const std::bad_alloc&) {
        return 0;
    }
}

uint64_t fea_direct_storage_bytes(const std::vector<int>& elements, int nodes_per_elem,
                                  uint64_t n_nodes,
                                  const std::vector<std::array<int, 2>>& extra_pairs) {
    try {
        std::vector<int> outer, rows;
        if (!node_graph(elements, nodes_per_elem, n_nodes, outer, rows, extra_pairs))
            return 0;
        const int nn = static_cast<int>(n_nodes);
        const int64_t kept = static_cast<int64_t>(rows.size());
        std::vector<double> values(static_cast<std::size_t>(kept), 1.0);
        Eigen::Map<const Eigen::SparseMatrix<double>> graph(nn, nn, kept, outer.data(),
                                                             rows.data(), values.data());
        // Fill of the factorization this build actually runs (default_solver_kind):
        // CHOLMOD's own analysis with the ordering CholmodFactorSolver picks, else the
        // in-tree supernodal LLT's. The two differ by more than 2x on the same graph
        // (2 mm tet10 bracket, 305k nodes: 6.9e7 vs 1.5e8 node-graph entries), so the
        // estimate must come from the solver that will factor.
        long double entries = 0.0L;
        // Unscaled, the forecast with CHOLMOD came within 8% of the bracket's measured peak
        // (6.83 GB forecast, 6.30 GB peak), too close for thread workspaces, BLAS buffers and
        // allocator slack on another machine: there x1.25, as in the element-count model. The
        // in-tree solver holds exactly what it counts. A cube of 101,901 nodes peaked at
        // 6.3 GB in a static study, against 7.9 unscaled.
#ifdef CHUDWARE_WITH_CHOLMOD
        constexpr long double kMargin = 1.25L;
        {
            const Eigen::SparseMatrix<double> lower = graph;
            CholmodLLT chol;
            choose_cholmod_ordering(chol.cholmod(), 3 * nn);
            chol.analyzePattern(lower);
            if (chol.info() != Eigen::Success) return 0;
            // lnz counts the scalar factor; CHOLMOD's relaxed supernodes store a little
            // more, which the 3x3 expansion below (it also counts fixed DOFs) covers:
            // the bracket's DOF factor measured 5.32e8 entries against 9 x 6.87e7.
            entries = static_cast<long double>(chol.cholmod().lnz);
        }
#else
        constexpr long double kMargin = 1.1L;
        {
            SupernodalLLT symbolic;
            if (!symbolic.analyze(graph)) return 0;
            // The multifrontal update matrices live beside the factor while it fills.
            entries = static_cast<long double>(symbolic.factor_entries()) +
                      static_cast<long double>(symbolic.update_entries_peak(3)) / 9.0L;
        }
#endif
        // Each node pair is a 3x3 block of the displacement system.
        const long double lower_pairs = static_cast<long double>(kept - nn);
        const long double factor = 9.0L * entries * sizeof(double);
        // Assembled stiffness (both triangles) and its reduced copy, values and indices.
        const long double matrix = 2.0L * 9.0L * (2.0L * lower_pairs + nn) *
                                   (sizeof(double) + sizeof(int));
        // Load, displacement, residual and recovered stress fields per node.
        const long double vectors = static_cast<long double>(nn) * 3 * 24 * sizeof(double);
        const long double total = kMargin * (factor + matrix + vectors + (64ull << 20));
        return total >= static_cast<long double>(UINT64_MAX) ? UINT64_MAX
                                                             : static_cast<uint64_t>(total);
    } catch (const std::bad_alloc&) {
        return 0;
    }
}

uint64_t fea_two_level_storage_bytes(const std::vector<int>& tets, uint64_t n_nodes, uint64_t node_pairs,
                                     const std::vector<std::array<int, 2>>& extra_pairs) {
    if (tets.size() % 10 != 0) return 0;
    for (const int n : tets)
        if (n < 0 || static_cast<uint64_t>(n) >= n_nodes) return 0;
    try {
        const std::vector<TwoLevel::Ends> ends = TwoLevel::node_ends(tets, n_nodes);
        std::vector<int> number(n_nodes, -1);
        int corners = 0;
        std::vector<int> four;
        four.reserve(tets.size() / 10 * 4);
        for (std::size_t e = 0; e < tets.size(); e += 10)
            for (std::size_t c = 0; c < 4; ++c) {
                int& at = number[static_cast<std::size_t>(tets[e + c])];
                if (at < 0) at = corners++;
                four.push_back(at);
            }
        std::vector<std::array<int, 2>> pairs;
        for (const auto& p : extra_pairs) {
            if (p[0] < 0 || p[1] < 0 || static_cast<uint64_t>(std::max(p[0], p[1])) >= n_nodes) return 0;
            for (const int a : ends[static_cast<std::size_t>(p[0])])
                for (const int b : ends[static_cast<std::size_t>(p[1])])
                    if (a >= 0 && b >= 0)
                        pairs.push_back({number[static_cast<std::size_t>(a)], number[static_cast<std::size_t>(b)]});
        }
        const uint64_t coarse = fea_direct_storage_bytes(four, 4, static_cast<uint64_t>(corners), pairs);
        if (coarse == 0) return 0;
        const long double nodes = static_cast<long double>(n_nodes);
        const IccgStorage s =
            two_level_storage(9 * (2 * static_cast<long double>(node_pairs + extra_pairs.size()) + nodes),
                              3 * nodes, nodes, static_cast<long double>(tets.size() / 10));
        const long double total = coarse + kIccgMargin * (s.matrix + s.solve) + (40ull << 20);
        return total >= static_cast<long double>(UINT64_MAX) ? UINT64_MAX : static_cast<uint64_t>(total);
    } catch (const std::bad_alloc&) {
        return 0;
    }
}

nlohmann::json fea_iterative_report_json(const FeaStaticResult& r) {
    using nlohmann::json;
    const auto& info = r.iterative;
    json steps = json::array();
    double worst = 0.0;
    bool finite = true;
    for (const auto& step : info.solves) {
        json entry{{"iterations", step.iterations},
                   {"relative_residual", std::isfinite(step.relative_residual)
                       ? json(step.relative_residual) : json(nullptr)},
                   {"converged", step.converged}};
        if (step.attained_floor > 0.0) entry["accepted_at_rounding_floor"] = step.attained_floor;
        steps.push_back(std::move(entry));
        finite = finite && std::isfinite(step.relative_residual);
        worst = std::max(worst, step.relative_residual);
    }
    return json{{"backend", r.solver},
                {"relative_tolerance", info.tolerance},
                {"iteration_limit_per_solve", info.iteration_limit},
                {"iterations_total", info.total_iterations},
                {"relative_residual_max", finite && !steps.empty()
                    ? json(worst) : json(nullptr)},
                {"aggregation", "one entry per attempted linear solve, in active-set order"},
                {"solves", std::move(steps)},
                {"conditioning_warning", r.conditioning_warning},
                {"memory", {{"model", "inspected_sparse_storage_bound_not_measured_peak"},
                            {"stage", info.admission_stage},
                            {"maximum_projected_peak_bytes", info.maximum_projected_peak_bytes},
                            {"projected_peak_bytes", info.projected_peak_bytes},
                            {"resident_at_admission_bytes", info.resident_at_admission_bytes},
                            {"free_dofs", info.free_dofs},
                            {"stored_nonzeros", info.stored_nonzeros}}}};
}

namespace {

// Cap the solver's worker threads so a long solve never eats every core — the GUI/render
// threads must keep running (the GUI keeps at least one thread). Caps both
// CHOLMOD's own OpenMP loops and the OpenMP-based system BLAS (FlexiBLAS/OpenBLAS) it calls.
// Env CHUDWARE_FEA_THREADS overrides; default = governor plan capped at hw-2 / 8.
// Size-adaptive: tiny systems stay serial (thread spawn costs more than the work).
int fea_solver_threads(long n_free) {
    // Size-adaptive parallelism (measured on tet10 3D elasticity, this box):
    //   * Tiny systems: thread spawn + OpenMP/BLAS setup costs MORE than the work. A ~10k-DOF
    //     factorize is 31 ms on 1 thread but 65 ms on 10 — so serialize the small solves.
    //   * Large systems: the supernodal DGEMM parallelizes, but past ~8 threads it saturates memory
    //     bandwidth and the nested CHOLMOD-OpenMP × OpenBLAS-OpenMP pools oversubscribe — a 106k-DOF
    //     factorize is 1.4 s at 8 threads but 2.3 s at 10. So cap at 8, which also frees more cores
    //     for the live GUI than hw-2 would.
    int want;
    if      (n_free <  20000) want = 1;
    else if (n_free <  60000) want = 4;
    else                      want = 8;
    // OpenMP uses its own threads. An adaptive cap for this phase must not
    // leave the shared pool at one worker for unrelated subsequent operations.
    return chudware::governor::plan_for(0, "fea_solver", governed_solver_threads(want)).workers;
}

// Threads for the element loops (assembly + stress recovery) — P1 / F3. These are pure
// per-element compute (B^T C B dense products) with deterministic output slots, so they
// scale near-linearly; unlike the factorization they don't saturate memory bandwidth
// early. Small meshes stay serial (thread spawn costs more than the work). Honours the
// same CHUDWARE_FEA_THREADS override as the solver cap; budget comes from the shared
// governor/pool so nested FEA+CFD cannot oversubscribe.
int fea_assembly_threads(int n_elems) {
#ifndef CHUDWARE_HAVE_OPENMP
    (void)n_elems;
    return 1;
#else
    if (n_elems < 4000) return 1;
    // ~1 KB working set per element as a coarse peak estimate for the assembly pass.
    const uint64_t est = static_cast<uint64_t>(std::max(0, n_elems)) * 1024ull;
    return chudware::governor::plan_for(est, "fea_assembly", governed_solver_threads()).workers;
#endif
}

// ── Triplet-free, fixed-pattern assembly ────────────────────────────────────────
//
// Every fixed node pins all THREE of its DOFs (that is the only fixture this kernel
// takes), so the reduced free-free system's rows are exactly the DOFs of the FREE
// nodes and its sparsity is a 3x3-BLOCK pattern over free-node adjacency. That lets
// the matrix be built without a triplet list at all: compute the pattern once, then
// scatter element values straight into the compressed arrays.
//
// Why it matters (this is where the memory refusals came from): a triplet list costs
// (3*npe)^2 * 16 bytes PER ELEMENT — 14.4 KB for one tet10 — and setFromTriplets then
// allocated the matrix, an index permutation and a transposed scratch copy ON TOP of
// it. A 100k-element tet10 therefore spent ~1.4 GB on triplets before the
// factorization had allocated a byte. The pattern path pays 12 bytes per STORED
// nonzero once, and duplicate element contributions are summed in place.
//
// The pattern also includes every bond tie and every CONTACT CANDIDATE (active or
// not), which makes it invariant across the active-set loop: an iteration is then a
// numeric refactorization on one cached symbolic analysis, and a released pair simply
// carries the value 0.0.
struct BlockPattern {
    int n_free_nodes = 0;
    std::vector<int> free_node;  // node id -> free-node index, or -1 when fixed
    std::vector<int> start;      // n_free_nodes+1 offsets into col
    std::vector<int> col;        // free-node column ids, ascending within one row

    int blocks() const { return static_cast<int>(col.size()); }
    // Value-array index of entry (i,j) of the 3x3 block at position p of column c.
    // Column-major storage (Eigen's default): column 3c+j owns 3*nb consecutive
    // values, block p occupying [3p, 3p+3). The pattern is symmetric, so a
    // column-major fill of a symmetric matrix and a row-major one coincide.
    inline int64_t value_index(int c, int p, int i, int j) const {
        const int b0 = start[static_cast<std::size_t>(c)];
        const int nb = start[static_cast<std::size_t>(c) + 1] - b0;
        return 9LL * b0 + static_cast<int64_t>(j) * 3 * nb + 3LL * p + i;
    }
    // Position of row-block r within column c. The pair is in the pattern by
    // construction (element cliques, bonds and contact candidates all seeded it), so
    // a miss is a programming error, not a data case: it returns -1 and callers drop
    // the contribution rather than corrupting a neighbouring entry.
    inline int block_pos(int c, int r) const {
        const int b0 = start[static_cast<std::size_t>(c)];
        const int b1 = start[static_cast<std::size_t>(c) + 1];
        const auto first = col.begin() + b0;
        const auto it = std::lower_bound(first, col.begin() + b1, r);
        if (it == col.begin() + b1 || *it != r) return -1;
        return static_cast<int>(it - first);
    }
};

// Free-node adjacency -> block pattern. extra_pairs carries the node pairs that are
// coupled by something other than an element (bond ties, contact candidates).
BlockPattern build_block_pattern(int n_nodes, const std::vector<int>& tets, int stride,
                                 const std::vector<int>& reduced,
                                 const std::vector<std::array<int, 2>>& extra_pairs,
                                 const SimCancelToken& cancel_token) {
    auto check_cancel = [&]() {
        if (cancel_token && cancel_token->load(std::memory_order_relaxed))
            throw std::runtime_error("fea_static: cancelled");
    };
    check_cancel();
    BlockPattern bp;
    bp.free_node.assign(static_cast<std::size_t>(n_nodes), -1);
    for (int nid = 0; nid < n_nodes; ++nid)
        if (reduced[static_cast<std::size_t>(nid) * 3] >= 0)
            bp.free_node[static_cast<std::size_t>(nid)] = bp.n_free_nodes++;
    const int nfn = bp.n_free_nodes;
    const std::size_t n_elems = stride > 0 ? tets.size() / static_cast<std::size_t>(stride) : 0;
    // Pass 1: how many adjacency slots each free node needs (duplicates included —
    // they are removed by the sort/unique below, and counting exactly would cost a
    // second hash pass for no memory saving).
    std::vector<int64_t> off(static_cast<std::size_t>(nfn) + 1, 0);
    for (std::size_t e = 0; e < n_elems; ++e) {
        if ((e & 4095) == 0) check_cancel();
        const int* tn = &tets[e * static_cast<std::size_t>(stride)];
        int nf = 0;
        for (int j = 0; j < stride; ++j)
            if (bp.free_node[static_cast<std::size_t>(tn[j])] >= 0) ++nf;
        for (int j = 0; j < stride; ++j) {
            const int r = bp.free_node[static_cast<std::size_t>(tn[j])];
            if (r >= 0) off[static_cast<std::size_t>(r) + 1] += nf;
        }
    }
    for (const auto& p : extra_pairs) {
        const int ra = bp.free_node[static_cast<std::size_t>(p[0])];
        const int rb = bp.free_node[static_cast<std::size_t>(p[1])];
        if (ra >= 0) off[static_cast<std::size_t>(ra) + 1] += (rb >= 0 ? 2 : 1);
        if (rb >= 0) off[static_cast<std::size_t>(rb) + 1] += (ra >= 0 ? 2 : 1);
    }
    for (int r = 0; r < nfn; ++r)
        off[static_cast<std::size_t>(r) + 1] += off[static_cast<std::size_t>(r)];
    std::vector<int> flat(static_cast<std::size_t>(off[static_cast<std::size_t>(nfn)]));
    std::vector<int64_t> cur(off.begin(), off.end() - 1);
    auto push = [&](int r, int c) { flat[static_cast<std::size_t>(cur[static_cast<std::size_t>(r)]++)] = c; };
    for (std::size_t e = 0; e < n_elems; ++e) {
        if ((e & 4095) == 0) check_cancel();
        const int* tn = &tets[e * static_cast<std::size_t>(stride)];
        for (int a = 0; a < stride; ++a) {
            const int r = bp.free_node[static_cast<std::size_t>(tn[a])];
            if (r < 0) continue;
            for (int b = 0; b < stride; ++b) {
                const int c = bp.free_node[static_cast<std::size_t>(tn[b])];
                if (c >= 0) push(r, c);
            }
        }
    }
    for (const auto& p : extra_pairs) {
        const int ra = bp.free_node[static_cast<std::size_t>(p[0])];
        const int rb = bp.free_node[static_cast<std::size_t>(p[1])];
        if (ra >= 0) { push(ra, ra); if (rb >= 0) push(ra, rb); }
        if (rb >= 0) { push(rb, rb); if (ra >= 0) push(rb, ra); }
    }
    // Sort/unique first, then allocate exactly the deduplicated adjacency. In
    // particular do not grow col geometrically beside the duplicate workspace.
    bp.start.assign(static_cast<std::size_t>(nfn) + 1, 0);
    int64_t unique_count = 0;
    for (int r = 0; r < nfn; ++r) {
        if ((r & 1023) == 0) check_cancel();
        int* b = flat.data() + off[static_cast<std::size_t>(r)];
        int* e2 = flat.data() + cur[static_cast<std::size_t>(r)];
        std::sort(b, e2);
        cur[static_cast<std::size_t>(r)] = std::unique(b, e2) - b;
        unique_count += cur[static_cast<std::size_t>(r)];
        // Guard before narrowing offsets, not after integer overflow.
        if (unique_count > 2000000000LL / 9)
            throw std::length_error("fea_static: reduced pattern exceeds the 32-bit sparse index limit");
        bp.start[static_cast<std::size_t>(r) + 1] = static_cast<int>(unique_count);
    }
    bp.col.reserve(static_cast<std::size_t>(unique_count));
    for (int r = 0; r < nfn; ++r) {
        const int* b = flat.data() + off[static_cast<std::size_t>(r)];
        bp.col.insert(bp.col.end(), b, b + cur[static_cast<std::size_t>(r)]);
    }
    return bp;
}

// Materialize the pattern as a compressed Eigen matrix with all-zero values. The
// index arrays are written once here; every later assembly (and every contact
// iteration) only touches valuePtr(), so the pattern — and the symbolic
// factorization taken from it — survives untouched.
bool make_pattern_matrix(const BlockPattern& bp, Eigen::SparseMatrix<double>& K,
                         std::string& err) {
    using Idx = Eigen::SparseMatrix<double>::StorageIndex;
    const int64_t blocks = static_cast<int64_t>(bp.col.size());
    const int64_t nnz = 9 * blocks;
    if (nnz > 2000000000LL) {
        err = "fea_static: reduced system needs " + std::to_string(nnz) +
              " stored nonzeros, past the 32-bit sparse index limit — coarsen the mesh "
              "or split the model";
        return false;
    }
    const int n = bp.n_free_nodes * 3;
    K.resize(n, n);
    K.resizeNonZeros(static_cast<Eigen::Index>(nnz));
    Idx* outer = K.outerIndexPtr();
    Idx* inner = K.innerIndexPtr();
    double* val = K.valuePtr();
    for (int c = 0; c < bp.n_free_nodes; ++c) {
        const int b0 = bp.start[static_cast<std::size_t>(c)];
        const int nb = bp.start[static_cast<std::size_t>(c) + 1] - b0;
        for (int j = 0; j < 3; ++j) {
            const int64_t colbase = 9LL * b0 + static_cast<int64_t>(j) * 3 * nb;
            outer[c * 3 + j] = static_cast<Idx>(colbase);
            for (int p = 0; p < nb; ++p) {
                const int r = bp.col[static_cast<std::size_t>(b0 + p)];
                for (int i = 0; i < 3; ++i) {
                    const int64_t idx = colbase + 3LL * p + i;
                    inner[idx] = static_cast<Idx>(r * 3 + i);
                    val[idx] = 0.0;
                }
            }
        }
    }
    outer[n] = static_cast<Idx>(nnz);
    return true;
}

// Accumulate one scalar into the pattern (used by bond ties and contact springs).
// A contribution whose row or column is a FIXED DOF is dropped, which is the correct
// penalty behaviour: the tie grounds the free side.
inline void add_entry(const BlockPattern& bp, double* val, int row_node, int col_node,
                      int i, int j, double v) {
    const int r = bp.free_node[static_cast<std::size_t>(row_node)];
    const int c = bp.free_node[static_cast<std::size_t>(col_node)];
    if (r < 0 || c < 0) return;
    const int p = bp.block_pos(c, r);
    if (p < 0) return;
    val[bp.value_index(c, p, i, j)] += v;
}

// Chunked element assembly: one chunk's element matrices are computed in PARALLEL
// into a bounded scratch buffer, then scattered SERIALLY in element order. Two
// consequences worth the shape: peak scratch is one chunk (~32 MB) instead of one
// dense matrix per element for the whole mesh, and the summation order into each
// matrix entry is element order — independent of thread count, so a solve is
// bit-for-bit reproducible whatever the host's core count.
//
// The public preflight has already rejected every invalid element, so a failing
// element callback here is a defensive path: it aborts the assembly instead of
// silently solving a partial domain.
template <int NPE, class KeFn>
bool assemble_chunked(int n_elems, const std::vector<int>& tets, const BlockPattern& bp,
                      double* val, KeFn&& ke_fn, const SimCancelToken& cancel_token,
                      int nthreads) {
    constexpr int EDOF = NPE * 3;
    constexpr int KE = EDOF * EDOF;
    // ~32 MB of element matrices per chunk (tet10: 4660 elements).
    const int chunk = std::max(1, static_cast<int>((32ull << 20) / (KE * sizeof(double))));
    std::vector<double> buf(static_cast<std::size_t>(std::min(chunk, std::max(1, n_elems))) * KE);
    std::vector<char> good(static_cast<std::size_t>(std::min(chunk, std::max(1, n_elems))), 0);
    for (int c0 = 0; c0 < n_elems; c0 += chunk) {
        if (cancel_token && cancel_token->load(std::memory_order_relaxed)) return false;
        const int c1 = std::min(n_elems, c0 + chunk);
#if defined(CHUDWARE_HAVE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(nthreads) if (nthreads > 1)
#endif
        for (int e = c0; e < c1; ++e) {
            Eigen::Matrix<double, EDOF, EDOF> Ke;
            const bool okay = ke_fn(e, Ke);
            good[static_cast<std::size_t>(e - c0)] = okay ? 1 : 0;
            if (okay) {
                double* dst = &buf[static_cast<std::size_t>(e - c0) * KE];
                Eigen::Map<Eigen::Matrix<double, EDOF, EDOF>> slot(dst);
                slot = Ke;
            }
        }
        for (int e = c0; e < c1; ++e) {
            if (!good[static_cast<std::size_t>(e - c0)]) return false;
            const double* Ke = &buf[static_cast<std::size_t>(e - c0) * KE];
            const int* tn = &tets[static_cast<std::size_t>(e) * NPE];
            for (int la = 0; la < NPE; ++la) {
                const int r = bp.free_node[static_cast<std::size_t>(tn[la])];
                if (r < 0) continue;
                for (int lb = 0; lb < NPE; ++lb) {
                    const int c = bp.free_node[static_cast<std::size_t>(tn[lb])];
                    if (c < 0) continue;
                    const int p = bp.block_pos(c, r);
                    if (p < 0) continue;
                    const int64_t base = bp.value_index(c, p, 0, 0);
                    const int nb = bp.start[static_cast<std::size_t>(c) + 1] -
                                   bp.start[static_cast<std::size_t>(c)];
                    for (int j = 0; j < 3; ++j)
                        for (int i = 0; i < 3; ++i)
                            val[base + static_cast<int64_t>(j) * 3 * nb + i] +=
                                Ke[(la * 3 + i) + (lb * 3 + j) * EDOF];
                }
            }
        }
    }
    return true;
}

void apply_solver_thread_cap(int n) {
#ifdef CHUDWARE_HAVE_OPENMP
    omp_set_num_threads(n);
#endif
    // Belt-and-suspenders for BLAS backends that read the env (FlexiBLAS/OpenBLAS honour these).
    const std::string s = std::to_string(n);
#if defined(_WIN32)
    _putenv_s("OMP_NUM_THREADS", s.c_str());
    _putenv_s("OPENBLAS_NUM_THREADS", s.c_str());
#else
    setenv("OMP_NUM_THREADS", s.c_str(), 1);
    setenv("OPENBLAS_NUM_THREADS", s.c_str(), 1);
#endif
    (void)n;
}

// ── Lightweight, env-gated phase profiler ────────────────────────────────────────
// Set CHUDWARE_FEA_PROFILE=1 to get a per-phase wall-clock + size/memory breakdown of a
// static solve on stderr. Each line is flushed immediately so, if the solve aborts
// (e.g. std::bad_alloc on a too-fine mesh -> SIGABRT), the LAST line printed localizes
// the death — a sampling profiler's report() never runs after an abort, this does.
// Costs nothing when the env var is unset (one getenv per solve).
//
// The SAME mark() boundaries also feed the always-on structured phase registry
// (prof/phases.h) as "solve.<label>" so RPC callers (engine_profile action="phases")
// get the per-phase breakdown without the env var: one clock read + one thread-local
// vector append per mark, so keeping it always-on is free at these coarse boundaries.
struct FeaProf {
    bool on = false;
    std::chrono::steady_clock::time_point t0;
    explicit FeaProf() {
        const char* e = std::getenv("CHUDWARE_FEA_PROFILE");
        on = e && e[0] && e[0] != '0';
        t0 = std::chrono::steady_clock::now();
    }
    // Milliseconds since the previous mark(), then re-anchor. Records the phase into the
    // structured registry always; prints "[fea] <label> = <ms>" only when env-enabled.
    void mark(const char* label) {
        const auto now = std::chrono::steady_clock::now();
        const double ms =
            std::chrono::duration<double, std::milli>(now - t0).count();
        t0 = now;
        chudware::prof::phases::add((std::string("solve.") + label).c_str(), ms);
        if (!on) return;
        std::fprintf(stderr, "[fea] %-22s %10.2f ms\n", label, ms);
        std::fflush(stderr);
    }
    template <typename... A>
    void note(const char* fmt, A... args) {
        if (!on) return;
        std::fprintf(stderr, "[fea] ");
        std::fprintf(stderr, fmt, args...);
        std::fprintf(stderr, "\n");
        std::fflush(stderr);
    }
};

// Lamé parameters (MPa) from E, nu (fea_static.py::_lame_from_material).
void lame(double E, double nu, double& lam, double& mu) {
    lam = E * nu / ((1.0 + nu) * (1.0 - 2.0 * nu));
    mu = E / (2.0 * (1.0 + nu));
}

// 6x6 Voigt isotropic elasticity matrix (_build_elasticity_matrix).
Eigen::Matrix<double, 6, 6> elasticity(double lam, double mu) {
    Eigen::Matrix<double, 6, 6> C = Eigen::Matrix<double, 6, 6>::Zero();
    C(0, 0) = C(1, 1) = C(2, 2) = lam + 2 * mu;
    C(0, 1) = C(0, 2) = C(1, 0) = C(1, 2) = C(2, 0) = C(2, 1) = lam;
    C(3, 3) = C(4, 4) = C(5, 5) = mu;
    return C;
}

// One tet4's strain-displacement matrix B (6x12) and volume (_tet4_stiffness_and_B).
// Returns false (vol=0) for a degenerate element.
bool tet4_B(const std::array<Eigen::Vector3d, 4>& ep, Eigen::Matrix<double, 6, 12>& B,
            double& vol) {
    Eigen::Matrix4d T;
    for (int j = 0; j < 4; ++j) {
        T(j, 0) = 1.0;
        T(j, 1) = ep[j].x();
        T(j, 2) = ep[j].y();
        T(j, 3) = ep[j].z();
    }
    double det = T.determinant();
    vol = std::abs(det) / 6.0;
    if (vol <= 0.0) return false;
    Eigen::Matrix4d Tinv = T.inverse();
    if (!Tinv.allFinite()) { vol = 0.0; return false; }
    // dN[i,j] = d(N_j)/d(x_i) = rows 1..3 of Tinv.
    Eigen::Matrix<double, 3, 4> dN = Tinv.block<3, 4>(1, 0);
    B.setZero();
    for (int j = 0; j < 4; ++j) {
        int col = j * 3;
        B(0, col + 0) = dN(0, j);
        B(1, col + 1) = dN(1, j);
        B(2, col + 2) = dN(2, j);
        B(3, col + 0) = dN(1, j); B(3, col + 1) = dN(0, j);
        B(4, col + 1) = dN(2, j); B(4, col + 2) = dN(1, j);
        B(5, col + 0) = dN(2, j); B(5, col + 2) = dN(0, j);
    }
    return true;
}

// ── Quadratic (10-node) isoparametric tet ─────────────────────────────────────
//
// Natural coords (r,s,t); volume coords L0=1-r-s-t, L1=r, L2=s, L3=t. Node ordering
// matches the gmsh MSH_TET_10 layout (mesher.cpp): corners 0..3, then mid-edge nodes
// on edges {0,1},{1,2},{2,0},{3,0},{3,2},{3,1} -> nodes 4..9.

// Shape-function derivatives dN/d{r,s,t} (10x3) at natural coords (r,s,t).
// dL0/dr=dL0/ds=dL0/dt=-1; dL1/dr=1; dL2/ds=1; dL3/dt=1 (others 0).
Eigen::Matrix<double, 10, 3> tet10_dN(double r, double s, double t) {
    const double L0 = 1.0 - r - s - t, L1 = r, L2 = s, L3 = t;
    // Per-volume-coord gradients in (r,s,t).
    const Eigen::Vector3d g0(-1.0, -1.0, -1.0), g1(1.0, 0.0, 0.0),
        g2(0.0, 1.0, 0.0), g3(0.0, 0.0, 1.0);
    Eigen::Matrix<double, 10, 3> dN;
    // Corner: N = L(2L-1) -> dN = (4L-1) dL.
    dN.row(0) = (4.0 * L0 - 1.0) * g0.transpose();
    dN.row(1) = (4.0 * L1 - 1.0) * g1.transpose();
    dN.row(2) = (4.0 * L2 - 1.0) * g2.transpose();
    dN.row(3) = (4.0 * L3 - 1.0) * g3.transpose();
    // Mid-edge: N = 4 La Lb -> dN = 4 (La dLb + Lb dLa).
    dN.row(4) = (4.0 * (L0 * g1 + L1 * g0)).transpose();  // edge {0,1}
    dN.row(5) = (4.0 * (L1 * g2 + L2 * g1)).transpose();  // edge {1,2}
    dN.row(6) = (4.0 * (L2 * g0 + L0 * g2)).transpose();  // edge {2,0}
    dN.row(7) = (4.0 * (L3 * g0 + L0 * g3)).transpose();  // edge {3,0}
    dN.row(8) = (4.0 * (L3 * g2 + L2 * g3)).transpose();  // edge {3,2}
    dN.row(9) = (4.0 * (L3 * g1 + L1 * g3)).transpose();  // edge {3,1}
    return dN;
}

// 4-point Gauss rule for a tet (degree-2 exact). Points in (r,s,t); each weight 1/24
// so the weights sum to 1/6 (the reference-tet volume in natural coords).
struct TetGauss4 {
    double pt[4][3];
    double w[4];
    TetGauss4() {
        const double a = 0.5854101966249685, b = 0.1381966011250105;
        const double P[4][3] = {{a, b, b}, {b, a, b}, {b, b, a}, {b, b, b}};
        for (int g = 0; g < 4; ++g) {
            for (int k = 0; k < 3; ++k) pt[g][k] = P[g][k];
            w[g] = 1.0 / 24.0;
        }
    }
};

// Gauss-point -> nodal extrapolation for the 4-point rule above, used by stress
// recovery. The rule's points sit at the volume coords (a,b,b,b) permuted, and
// a = 1-3b, so for a field that is LINEAR in the volume coords the Gauss values
// relate to the corner values by M = (a-b)P + b*ones (P a permutation). Its inverse
// is (P^T - b*ones)/(a-b), i.e. corner_i = sqrt(5) * (g[GP_AT_CORNER[i]] - b*sum(g)),
// because 1/(a-b) = sqrt(5) and (b/(a-b))/(1 + 4b/(a-b)) = b for these a,b. Corner k
// is the one where L_k = a, which is Gauss point 3,0,1,2 for corners 0,1,2,3.
constexpr int TET10_GP_AT_CORNER[4] = {3, 0, 1, 2};
constexpr double TET10_EXTRAP_SCALE = 2.2360679774997896;  // sqrt(5) = 1/(a-b)
constexpr double TET10_EXTRAP_B = 0.1381966011250105;      // b
// Mid-edge slots 4..9 bisect these corner pairs (tet10_dN's node ordering).
constexpr int TET10_MID_EDGE[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};

// Build B (6x30) at one Gauss point for a tet10 with corner+mid-edge node coords `ep`
// (10 entries). Returns false if the Jacobian is degenerate; on success sets detJ and
// the spatial shape-function gradients dNxyz (10x3, dNi/d{x,y,z}).
bool tet10_B_at(const std::array<Eigen::Vector3d, 10>& ep, double r, double s, double t,
                Eigen::Matrix<double, 6, 30>& B, double& detJ,
                Eigen::Matrix<double, 10, 3>& dNxyz) {
    const Eigen::Matrix<double, 10, 3> dNrst = tet10_dN(r, s, t);
    // Jacobian J(3x3): J(i,j) = d x_i / d xi_j = sum_n ep[n](i) * dNrst(n,j).
    Eigen::Matrix3d J = Eigen::Matrix3d::Zero();
    for (int n = 0; n < 10; ++n) J += ep[n] * dNrst.row(n);
    detJ = J.determinant();
    if (!(std::abs(detJ) > 0.0)) return false;
    Eigen::Matrix3d Jinv = J.inverse();
    if (!Jinv.allFinite()) return false;
    // dN/d{x,y,z} = dN/d{r,s,t} * Jinv  (row n: grad in natural * Jinv = grad in space).
    dNxyz = dNrst * Jinv;
    B.setZero();
    for (int n = 0; n < 10; ++n) {
        const int col = n * 3;
        const double dx = dNxyz(n, 0), dy = dNxyz(n, 1), dz = dNxyz(n, 2);
        B(0, col + 0) = dx;
        B(1, col + 1) = dy;
        B(2, col + 2) = dz;
        B(3, col + 0) = dy; B(3, col + 1) = dx;
        B(4, col + 1) = dz; B(4, col + 2) = dy;
        B(5, col + 0) = dz; B(5, col + 2) = dx;
    }
    return true;
}

// ── hex8 (8-node trilinear hexahedron) ──────────────────────────────────────────
// Natural-coord node ordering matches the structured grid emitted by mesh_box_hex:
// bottom face (zeta=-1) corners 0,1,2,3 CCW, top face (zeta=+1) corners 4,5,6,7.
constexpr int HEX_NAT[8][3] = {{-1, -1, -1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1},
                               {-1, -1, 1},  {1, -1, 1},  {1, 1, 1},  {-1, 1, 1}};

// 2x2x2 Gauss rule (8 points at +-1/sqrt(3), unit weights).
struct HexGauss8 {
    double pt[8][3];
    double w[8];
    HexGauss8() {
        const double g = 0.5773502691896257;  // 1/sqrt(3)
        for (int i = 0; i < 8; ++i) {
            for (int k = 0; k < 3; ++k) pt[i][k] = HEX_NAT[i][k] * g;
            w[i] = 1.0;
        }
    }
};

// Shape-function natural gradients (8x3) at (xi,eta,zeta): dNi/d{xi,eta,zeta}.
Eigen::Matrix<double, 8, 3> hex8_dN(double xi, double eta, double zeta) {
    Eigen::Matrix<double, 8, 3> dN;
    for (int n = 0; n < 8; ++n) {
        const double X = HEX_NAT[n][0], Y = HEX_NAT[n][1], Z = HEX_NAT[n][2];
        dN(n, 0) = 0.125 * X * (1 + Y * eta) * (1 + Z * zeta);
        dN(n, 1) = 0.125 * (1 + X * xi) * Y * (1 + Z * zeta);
        dN(n, 2) = 0.125 * (1 + X * xi) * (1 + Y * eta) * Z;
    }
    return dN;
}

// Build B (6x24) at one Gauss point for a hex8 with corner coords `ep` (8 entries).
// Returns false if the Jacobian is degenerate; on success sets detJ.
bool hex8_B_at(const std::array<Eigen::Vector3d, 8>& ep, double xi, double eta, double zeta,
               Eigen::Matrix<double, 6, 24>& B, double& detJ) {
    const Eigen::Matrix<double, 8, 3> dNrst = hex8_dN(xi, eta, zeta);
    Eigen::Matrix3d J = Eigen::Matrix3d::Zero();
    for (int n = 0; n < 8; ++n) J += ep[n] * dNrst.row(n);
    detJ = J.determinant();
    if (!(std::abs(detJ) > 0.0)) return false;
    Eigen::Matrix3d Jinv = J.inverse();
    if (!Jinv.allFinite()) return false;
    const Eigen::Matrix<double, 8, 3> dNxyz = dNrst * Jinv;
    B.setZero();
    for (int n = 0; n < 8; ++n) {
        const int col = n * 3;
        const double dx = dNxyz(n, 0), dy = dNxyz(n, 1), dz = dNxyz(n, 2);
        B(0, col + 0) = dx;
        B(1, col + 1) = dy;
        B(2, col + 2) = dz;
        B(3, col + 0) = dy; B(3, col + 1) = dx;
        B(4, col + 1) = dz; B(4, col + 2) = dy;
        B(5, col + 0) = dz; B(5, col + 2) = dx;
    }
    return true;
}

// ── Small-strain J2 plasticity: element quadrature, radial return, tangent ───────
//
// The plastic path integrates a material state at every Gauss point, so it needs the
// same B operators the three element kernels above build, but reached through ONE
// runtime-dispatched call: the Newton loop is written once for tet4/tet10/hex8
// instead of three times. The 6x30 buffer is the tet10 worst case; a tet4 uses its
// leading 12 columns and a hex8 its leading 24, which is why every consumer slices
// with leftCols(edof).

// Gauss points per element for the plastic path. tet4's isoparametric map is affine,
// so its strain is constant and ONE point integrates it exactly — the same statement
// the elastic tet4 assembly makes by multiplying by the element volume.
inline int plastic_gauss_count(int nodes_per_elem) {
    return nodes_per_elem == 10 ? 4 : (nodes_per_elem == 8 ? 8 : 1);
}

// B and the integration weight (mm^3, i.e. |detJ| * w_gauss) at Gauss point `g` of
// one element whose node coordinates are `ep` (nodes_per_elem entries). false on a
// degenerate Jacobian.
}  // namespace

bool fea_element_gauss_b(int nodes_per_elem, const Eigen::Vector3d* ep, int g,
                     Eigen::Matrix<double, 6, 30>& B, double& weight) {
    B.setZero();
    if (nodes_per_elem == 10) {
        static const TetGauss4 gauss;
        std::array<Eigen::Vector3d, 10> pts;
        for (int j = 0; j < 10; ++j) pts[static_cast<std::size_t>(j)] = ep[j];
        Eigen::Matrix<double, 6, 30> Bl;
        Eigen::Matrix<double, 10, 3> dNxyz;
        double detJ = 0.0;
        if (!tet10_B_at(pts, gauss.pt[g][0], gauss.pt[g][1], gauss.pt[g][2], Bl, detJ,
                        dNxyz))
            return false;
        B = Bl;
        weight = std::abs(detJ) * gauss.w[g];
        return true;
    }
    if (nodes_per_elem == 8) {
        static const HexGauss8 hg;
        std::array<Eigen::Vector3d, 8> pts;
        for (int j = 0; j < 8; ++j) pts[static_cast<std::size_t>(j)] = ep[j];
        Eigen::Matrix<double, 6, 24> Bl;
        double detJ = 0.0;
        if (!hex8_B_at(pts, hg.pt[g][0], hg.pt[g][1], hg.pt[g][2], Bl, detJ)) return false;
        B.leftCols<24>() = Bl;
        weight = std::abs(detJ) * hg.w[g];
        return true;
    }
    std::array<Eigen::Vector3d, 4> pts;
    for (int j = 0; j < 4; ++j) pts[static_cast<std::size_t>(j)] = ep[j];
    Eigen::Matrix<double, 6, 12> Bl;
    double vol = 0.0;
    if (!tet4_B(pts, Bl, vol)) return false;
    B.leftCols<12>() = Bl;
    weight = vol;
    return true;
}

double fea_held_heat_at(const double* corners, int nodes_per_elem, int gauss_point) {
    static const TetGauss4 gauss;
    double held = 0.0;
    for (int c = 0; c < 4; ++c)
        // The point next to corner c counts it with 0.585, and the other three with 0.138 each.
        held += corners[c] * (nodes_per_elem != 10 ? 0.25
                              : TET10_GP_AT_CORNER[c] == gauss_point ? gauss.pt[0][0] : gauss.pt[0][1]);
    return held;
}

bool fea_add_held_heat(const std::vector<double>& points, const std::vector<int>& tets, int nodes_per_elem,
                       const std::vector<double>& held_mpa, std::vector<double>& nodal_forces) {
    const std::size_t per = static_cast<std::size_t>(nodes_per_elem);
    const int points_in = nodes_per_elem == 10 ? 4 : 1;
    std::array<Eigen::Vector3d, 10> at;
    Eigen::Matrix<double, 6, 30> B;
    for (std::size_t e = 0; e * per < tets.size(); ++e) {
        const int* node = &tets[e * per];
        for (std::size_t j = 0; j < per; ++j) at[j] = Eigen::Vector3d::Map(&points[3 * static_cast<std::size_t>(node[j])]);
        for (int g = 0; g < points_in; ++g) {
            double weight = 0.0;
            if (!fea_element_gauss_b(nodes_per_elem, at.data(), g, B, weight)) return false;
            const double held = fea_held_heat_at(&held_mpa[4 * e], nodes_per_elem, g);
            for (std::size_t j = 0; j < per; ++j)
                for (std::size_t k = 0; k < 3; ++k)
                    nodal_forces[3 * static_cast<std::size_t>(node[j]) + k] +=
                        weight * held * B(static_cast<Eigen::Index>(k), static_cast<Eigen::Index>(3 * j + k));
        }
    }
    return true;
}

namespace {

// For every node, what a stress there keeps when nothing pushes on the surface: the projection
// along the surface, along the edge, or nothing at a corner. All of it inside the part and at `held` nodes.
std::vector<Eigen::Matrix3d> free_surface_projections(const std::vector<double>& points, const std::vector<int>& tets,
                                                      const std::vector<int>& held) {
    using Face = std::pair<std::array<int, 3>, std::array<int, 3>>;  // corners, mid-edge nodes
    std::vector<Face> faces;
    for (std::size_t e = 0; e < tets.size(); e += 10)
        for (int opposite = 0; opposite < 4; ++opposite) {
            Face face;
            std::size_t n = 0;
            for (int k = 0; k < 4; ++k)
                if (k != opposite) face.first[n++] = tets[e + static_cast<std::size_t>(k)];
            n = 0;
            for (std::size_t k = 0; k < 6; ++k)
                if (TET10_MID_EDGE[k][0] != opposite && TET10_MID_EDGE[k][1] != opposite)
                    face.second[n++] = tets[e + 4 + k];
            std::sort(face.first.begin(), face.first.end());
            faces.push_back(face);
        }
    std::sort(faces.begin(), faces.end());
    const auto at = [&](int node) {
        return Eigen::Vector3d(Eigen::Vector3d::Map(&points[3 * static_cast<std::size_t>(node)]));
    };
    std::vector<Eigen::Matrix3d> out(points.size() / 3, Eigen::Matrix3d::Zero());
    for (std::size_t i = 0; i < faces.size(); ++i) {
        const auto& [corners, middles] = faces[i];
        if ((i > 0 && corners == faces[i - 1].first) || (i + 1 < faces.size() && corners == faces[i + 1].first)) continue;
        const Eigen::Vector3d n = (at(corners[1]) - at(corners[0])).cross(at(corners[2]) - at(corners[0])).normalized();
        for (const auto& nodes : {corners, middles})
            for (int node : nodes) out[static_cast<std::size_t>(node)] += n * n.transpose();
    }
    for (int node : held) out[static_cast<std::size_t>(node)].setZero();
    for (Eigen::Matrix3d& normals : out) {
        const double count = normals.trace();
        Eigen::Matrix3d keep = Eigen::Matrix3d::Identity();
        if (count > 0.0) {
            const Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> axes(normals / count);
            for (int c = 0; c < 3; ++c)  // the facets of a round face differ by less than this
                if (axes.eigenvalues()(c) > 0.1) keep -= axes.eigenvectors().col(c) * axes.eigenvectors().col(c).transpose();
        }
        normals = keep;
    }
    return out;
}

}  // namespace

namespace {

// Stress of a ten-node element that moves by `u`: at its four Gauss points, and carried on to its nodes.
struct Tet10Stress {
    Eigen::Matrix<double, 6, 1> gauss[4], at[10];
    double weight[4], volume = 0.0;
};

bool tet10_stress(const std::vector<double>& points, const int* el, const Eigen::Matrix<double, 6, 6>& C,
                  const double* u, Tet10Stress& out, const double* about = nullptr, double share = 0.0) {
    Eigen::Vector3d x[10];
    Eigen::Matrix<double, 30, 1> ue;
    Eigen::Matrix<double, 3, 10> far, rest;  // `about`, and what comes on top
    for (int j = 0; about && j < 10; ++j) {
        const std::size_t d = 3 * static_cast<std::size_t>(el[j]);
        far.col(j) = Eigen::Map<const Eigen::Vector3d>(about + d);
        rest.col(j) = Eigen::Map<const Eigen::Vector3d>(u + d) - share * far.col(j);
    }
    for (int j = 0; j < 10; ++j) {
        x[j] = Eigen::Map<const Eigen::Vector3d>(&points[3 * static_cast<std::size_t>(el[j])]);
        ue.segment<3>(3 * j) = Eigen::Map<const Eigen::Vector3d>(u + 3 * static_cast<std::size_t>(el[j]));
    }
    Eigen::Matrix<double, 6, 1> sum = Eigen::Matrix<double, 6, 1>::Zero();
    out.volume = 0.0;
    for (int g = 0; g < 4; ++g) {
        Eigen::Matrix<double, 6, 30> B;
        if (!fea_element_gauss_b(10, x, g, B, out.weight[g])) return false;
        Eigen::Matrix<double, 6, 1> strain = B * ue;
        if (about) {
            Eigen::Matrix<double, 10, 3> gradient;
            for (int j = 0; j < 10; ++j) gradient.row(j) << B(0, 3 * j), B(1, 3 * j + 1), B(2, 3 * j + 2);
            const Eigen::Matrix3d turned = far * gradient, both = turned.transpose() * (0.5 * share * turned + rest * gradient);
            strain.head<3>() += both.diagonal();
            strain.tail<3>() += Eigen::Vector3d(both(0, 1) + both(1, 0), both(1, 2) + both(2, 1), both(0, 2) + both(2, 0));
        }
        sum += out.gauss[g] = C * strain;
        out.volume += out.weight[g];
    }
    for (int k = 0; k < 4; ++k)
        out.at[k] = TET10_EXTRAP_SCALE * (out.gauss[TET10_GP_AT_CORNER[k]] - TET10_EXTRAP_B * sum);
    for (int k = 0; k < 6; ++k) out.at[4 + k] = 0.5 * (out.at[TET10_MID_EDGE[k][0]] + out.at[TET10_MID_EDGE[k][1]]);
    return true;
}

Eigen::Matrix<double, 6, 6> stiffness_of(const FeaMaterial& m) {
    if (m.stiffness_mpa) return Eigen::Map<const Eigen::Matrix<double, 6, 6>>(m.stiffness_mpa->data());
    const double mu = m.E_mpa / (2.0 * (1.0 + m.nu));
    return elasticity(2.0 * mu * m.nu / (1.0 - 2.0 * m.nu), mu);
}

}  // namespace

std::vector<Eigen::Matrix<double, 6, 1>> fea_nodal_stress(const std::vector<double>& points, const std::vector<int>& tets,
                                                          double E_mpa, double nu, const FeaMaterials& materials,
                                                          const double* u, std::vector<double>* scatter, const double* about, double share_of_it) {
    std::vector<Eigen::Matrix<double, 6, 6>> C;
    for (const FeaMaterial& m : materials.materials) C.push_back(stiffness_of(m));
    if (C.empty()) C.push_back(stiffness_of({E_mpa, nu, 0.0}));
    std::vector<Eigen::Matrix<double, 6, 1>> mean(points.size() / 3, Eigen::Matrix<double, 6, 1>::Zero());
    std::vector<double> share(mean.size(), 0.0), squares(scatter ? mean.size() : 0, 0.0);
    std::vector<int> material(squares.size(), -1);
    const auto von_mises_squared = [](const Eigen::Matrix<double, 6, 1>& s) {
        return 0.5 * ((s(0) - s(1)) * (s(0) - s(1)) + (s(1) - s(2)) * (s(1) - s(2)) + (s(2) - s(0)) * (s(2) - s(0))) +
               3.0 * s.tail<3>().squaredNorm();
    };
    Tet10Stress element;
    for (std::size_t e = 0; e < tets.size() / 10; ++e) {
        const int* el = &tets[e * 10];
        const int own = materials.elem_material.empty() ? 0 : materials.elem_material[e];
        if (!tet10_stress(points, el, C[static_cast<std::size_t>(own)], u, element, about, share_of_it)) return {};
        if (!materials.held_heat_mpa.empty()) {
            const double* held = &materials.held_heat_mpa[4 * e];
            for (int k = 0; k < 10; ++k)
                element.at[k].head<3>().array() -=
                    k < 4 ? held[k] : 0.5 * (held[TET10_MID_EDGE[k - 4][0]] + held[TET10_MID_EDGE[k - 4][1]]);
        }
        for (int k = 0; k < 10; ++k) {
            const auto node = static_cast<std::size_t>(el[k]);
            mean[node] += element.volume * element.at[k];
            share[node] += element.volume;
            if (!scatter) continue;
            squares[node] += element.volume * von_mises_squared(element.at[k]);
            if (material[node] >= 0 && material[node] != own) squares[node] = std::numeric_limits<double>::quiet_NaN();
            material[node] = own;
        }
    }
    for (std::size_t i = 0; i < mean.size(); ++i)
        if (share[i] > 0.0) mean[i] /= share[i];
    if (scatter) {
        scatter->assign(mean.size(), 0.0);
        for (std::size_t i = 0; i < mean.size(); ++i)
            if (share[i] > 0.0) {
                const double apart = squares[i] / share[i] - von_mises_squared(mean[i]);
                (*scatter)[i] = apart < 0.0 ? 0.0 : std::sqrt(apart);
            }
    }
    return mean;
}

std::vector<double> fea_mesh_energy_error(const std::vector<double>& points, const std::vector<int>& tets,
                                          double E_mpa, double nu, const FeaMaterials& materials,
                                          const std::vector<int>& held, const std::vector<double>& shapes) {
    using Six = Eigen::Matrix<double, 6, 1>;
    const std::size_t count = tets.size() / 10, nodes = points.size() / 3;
    const std::vector<Eigen::Matrix3d> keep = free_surface_projections(points, tets, held);
    std::vector<std::array<Six, 4>> stress(count);
    std::vector<std::array<double, 4>> weight(count);
    std::vector<double> out;
    for (const double* u = shapes.data(); u != shapes.data() + shapes.size(); u += points.size()) {
        double error = 0.0, energy = 0.0;
        for (std::size_t m = 0; m < std::max<std::size_t>(materials.materials.size(), 1); ++m) {
            const auto of_another = [&](std::size_t e) {
                return !materials.elem_material.empty() && materials.elem_material[e] != m;
            };
            const Eigen::Matrix<double, 6, 6> C = stiffness_of(materials.materials.empty() ? FeaMaterial{E_mpa, nu, 0.0}
                                                                                           : materials.materials[m]),
                                              compliance = C.inverse();
            std::vector<Six> mean(nodes, Six::Zero());
            std::vector<double> share(nodes, 0.0);
            for (std::size_t e = 0; e < count; ++e) {
                if (of_another(e)) continue;
                const int* el = &tets[e * 10];
                Tet10Stress element;
                if (!tet10_stress(points, el, C, u, element))
                    return std::vector<double>(shapes.size() / points.size(), std::numeric_limits<double>::quiet_NaN());
                for (int g = 0; g < 4; ++g) stress[e][g] = element.gauss[g], weight[e][g] = element.weight[g];
                for (int k = 0; k < 10; ++k) {
                    mean[static_cast<std::size_t>(el[k])] += element.volume * element.at[k];
                    share[static_cast<std::size_t>(el[k])] += element.volume;
                }
            }
            for (std::size_t node = 0; node < nodes; ++node) {
                if (!(share[node] > 0.0)) continue;
                const Six s = mean[node] / share[node];
                Eigen::Matrix3d full;
                full << s(0), s(3), s(5), s(3), s(1), s(4), s(5), s(4), s(2);
                full = keep[node] * full * keep[node];
                mean[node] << full(0, 0), full(1, 1), full(2, 2), full(0, 1), full(1, 2), full(2, 0);
            }
            for (std::size_t e = 0; e < count; ++e) {
                if (of_another(e)) continue;
                const auto at = [&](int k) -> const Six& {
                    return mean[static_cast<std::size_t>(tets[e * 10 + static_cast<std::size_t>(k)])];
                };
                for (int corner = 0; corner < 4; ++corner) {  // each point lies at 1-3b from its corner and b from the others
                    const int g = TET10_GP_AT_CORNER[corner];
                    const auto L = [&](int k) { return k == corner ? 1.0 - 3.0 * TET10_EXTRAP_B : TET10_EXTRAP_B; };
                    Six gap = -stress[e][g];
                    for (int k = 0; k < 4; ++k) gap += L(k) * (2.0 * L(k) - 1.0) * at(k);
                    for (int k = 0; k < 6; ++k) gap += 4.0 * L(TET10_MID_EDGE[k][0]) * L(TET10_MID_EDGE[k][1]) * at(4 + k);
                    error += weight[e][g] * gap.dot(compliance * gap);
                    energy += weight[e][g] * stress[e][g].dot(compliance * stress[e][g]);
                }
            }
        }
        // Over seven parts from coarse to fine the bare estimate came to 0.5 to 1 of the real error.
        constexpr double kMeasured = 1.5;
        out.push_back(std::min(kMeasured * error / energy, 0.75));
    }
    return out;
}

namespace {

// The Voigt deviatoric projector, as the operator that turns an ENGINEERING strain
// vector into 1/(2mu) of the deviatoric stress it causes: C = K*(1 (x) 1) + 2mu*Idev
// with 1 (x) 1 the ones-block on the normal components. It is the piece of the
// elastic operator the plastic flow softens, so the consistent tangent is written as
// a correction to C rather than re-derived from lambda and mu.
const Eigen::Matrix<double, 6, 6>& plastic_idev() {
    static const Eigen::Matrix<double, 6, 6> Id = [] {
        Eigen::Matrix<double, 6, 6> m = Eigen::Matrix<double, 6, 6>::Zero();
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) m(i, j) = (i == j) ? 2.0 / 3.0 : -1.0 / 3.0;
        for (int i = 3; i < 6; ++i) m(i, i) = 0.5;
        return m;
    }();
    return Id;
}

// ── Radial return (closest-point projection) for J2 with linear isotropic hardening.
//
// Given the total strain at this Gauss point and the CONVERGED plastic state of the
// previous increment, the elastic predictor is sigma_tr = C(eps - eps_p_n). Its
// deviator s_tr fixes the flow direction N = 1.5*s_tr/q_tr (so N:N = 3/2 and the
// plastic strain increment is d_eq * N), and for a yield stress linear in the
// equivalent plastic strain the consistency condition
//
//     q_tr - 3mu*d_eq = yield + H*(eq_n + d_eq)
//
// is linear too, so the return is CLOSED FORM: d_eq = (q_tr - Y_n)/(3mu + H). No
// local iteration, and therefore no local convergence failure to propagate into the
// global Newton loop.
//
// `tangent` receives the CONSISTENT (algorithmic) tangent, not the continuum one:
//
//     D = C - 2mu(1-theta) Idev + [ (4/3)mu(1-theta) - 4mu^2/(3mu+H) ] N N^T
//     theta = 1 - 3mu*d_eq/q_tr
//
// which is Simo & Hughes Box 3.2 written in engineering Voigt (their n (x) n is
// (2/3) N N^T here). Using the continuum tangent instead costs Newton its quadratic
// convergence exactly where the step is largest, which on a bearing edge is every
// increment that matters.
//
// Voigt convention: stress-like vectors are [xx,yy,zz,xy,yz,xz] and strain-like ones
// carry ENGINEERING shear (gamma = 2*eps_ij), which is what tet4_B/tet10_B_at emit
// and what `elasticity()` expects — so eps_p is stored with engineering shear too
// and C*(eps - eps_p) is the stress with no conversion anywhere.
void plastic_radial_return(const Eigen::Matrix<double, 6, 6>& C, double mu, double Y0,
                           double H, const Eigen::Matrix<double, 6, 1>& eps,
                           const double* eps_p_n, double eq_n,
                           Eigen::Matrix<double, 6, 1>& stress, double* eps_p_out,
                           double& eq_out, Eigen::Matrix<double, 6, 6>* tangent) {
    Eigen::Matrix<double, 6, 1> ep_n;
    for (int i = 0; i < 6; ++i) ep_n(i) = eps_p_n[i];
    stress = C * (eps - ep_n);
    eq_out = eq_n;
    if (eps_p_out)
        for (int i = 0; i < 6; ++i) eps_p_out[i] = ep_n(i);
    const double p = (stress(0) + stress(1) + stress(2)) / 3.0;
    Eigen::Matrix<double, 6, 1> dev = stress;
    for (int i = 0; i < 3; ++i) dev(i) -= p;
    const double dd = dev(0) * dev(0) + dev(1) * dev(1) + dev(2) * dev(2) +
                      2.0 * (dev(3) * dev(3) + dev(4) * dev(4) + dev(5) * dev(5));
    const double q_tr = std::sqrt(1.5 * dd);
    const double Y = Y0 + H * eq_n;
    if (!(q_tr > Y) || !(q_tr > 0.0)) {
        if (tangent) *tangent = C;
        return;
    }
    const double d_eq = (q_tr - Y) / (3.0 * mu + H);
    const Eigen::Matrix<double, 6, 1> N = dev * (1.5 / q_tr);
    stress -= (2.0 * mu * d_eq) * N;
    eq_out = eq_n + d_eq;
    if (eps_p_out) {
        for (int i = 0; i < 3; ++i) eps_p_out[i] = ep_n(i) + d_eq * N(i);
        // Engineering shear: the plastic strain TENSOR gains d_eq*N_ij, so the
        // engineering component gains twice that.
        for (int i = 3; i < 6; ++i) eps_p_out[i] = ep_n(i) + 2.0 * d_eq * N(i);
    }
    if (tangent) {
        const double theta = 1.0 - 3.0 * mu * d_eq / q_tr;
        const double coef_n =
            (4.0 / 3.0) * mu * (1.0 - theta) - 4.0 * mu * mu / (3.0 * mu + H);
        *tangent = C - (2.0 * mu * (1.0 - theta)) * plastic_idev() +
                   coef_n * (N * N.transpose());
    }
}

}  // namespace

// ── Prepared-system (factor) cache for load-only repeats ─────────────────────────
// tet10/hex8 only: reuses reduced DOF map + assembled K + numeric factorization when
// mesh / element order / material (E,nu) / fixtures / bond springs match. Loads and
// yield strength do NOT enter the key. tet4 stays on the uncached SparseLU path so
// the Python oracle parity harness remains byte-identical.
namespace fea_factor_cache_detail {

inline uint64_t factor_fnv1a(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const auto* b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
inline uint64_t factor_system_key(const std::vector<double>& points, const std::vector<int>& tets,
                           double E_mpa, double nu, const std::vector<int>& fixed_nodes,
                           int nodes_per_elem, const std::vector<BondSpring>& bond_springs,
                           const std::vector<int>& roller_dofs) {
    uint64_t h = factor_fnv1a(points.data(), points.size() * sizeof(double));
    // A forced backend must never reuse another backend's retained factor.
    const char* backend = std::getenv("CHUDWARE_FEA_SOLVER");
    if (backend) h = factor_fnv1a(backend, std::strlen(backend), h);
    h = factor_fnv1a(tets.data(), tets.size() * sizeof(int), h);
    h = factor_fnv1a(&E_mpa, sizeof E_mpa, h);
    h = factor_fnv1a(&nu, sizeof nu, h);
    h = factor_fnv1a(&nodes_per_elem, sizeof nodes_per_elem, h);
    std::vector<int> fx = fixed_nodes;
    std::sort(fx.begin(), fx.end());
    fx.erase(std::unique(fx.begin(), fx.end()), fx.end());
    h = factor_fnv1a(fx.data(), fx.size() * sizeof(int), h);
    std::vector<int> rd = roller_dofs;
    std::sort(rd.begin(), rd.end());
    rd.erase(std::unique(rd.begin(), rd.end()), rd.end());
    const uint64_t n_rd = rd.size();
    h = factor_fnv1a(&n_rd, sizeof n_rd, h);
    h = factor_fnv1a(rd.data(), rd.size() * sizeof(int), h);
    std::vector<BondSpring> bs = bond_springs;
    std::sort(bs.begin(), bs.end(), [](const BondSpring& x, const BondSpring& y) {
        if (x.a != y.a) return x.a < y.a;
        if (x.b != y.b) return x.b < y.b;
        return x.k < y.k;
    });
    for (const BondSpring& s : bs) {
        h = factor_fnv1a(&s.a, sizeof s.a, h);
        h = factor_fnv1a(&s.b, sizeof s.b, h);
        h = factor_fnv1a(s.k.data(), sizeof s.k, h);
    }
    return h;
}
// One factorization of the reduced SPD stiffness, with the symbolic step (analyze)
// separated from the numeric one (factorize). The split is what lets the contact
// active-set loop pay for ONE ordering + elimination tree and then only refactor:
// its pattern is iteration-invariant by construction (every candidate pair is in the
// pattern), so only the values change.
struct FactorSolver {
    virtual ~FactorSolver() = default;
    virtual bool analyze(const Eigen::SparseMatrix<double>& K) = 0;
    virtual bool factorize(const Eigen::SparseMatrix<double>& K) = 0;
    // The next step of a contact solve. A solver may keep what cannot have changed since the last one.
    virtual bool refactorize(const Eigen::SparseMatrix<double>& K) { return factorize(K); }
    virtual Eigen::VectorXd solve(const Eigen::VectorXd& ff) = 0;
    virtual bool ok() const = 0;
    // Bytes the retained factor occupies — measured from the factor itself where the
    // backend exposes it, so the factor cache accounts for what it actually holds.
    virtual uint64_t factor_bytes() const = 0;
    virtual const char* label() const = 0;
};

// The reduced stiffness (Dirichlet rows eliminated during assembly) is symmetric
// positive definite, so a Cholesky-family factorization is the right tool:
// SimplicialLDLT stores ONE triangular factor under an AMD fill-reducing permutation,
// where SparseLU stores L and U from COLAMD with partial pivoting it does not need.
// AMDOrdering is spelled out rather than left implicit because the ordering is half
// the memory story on a 3D solid.
//
// This is the pure-Eigen path CHUDWARE_FEA_SOLVER=ldlt selects, including as
// fallback for the contact-specific LDLT. MEASURED on this box (100 mm box, Kuhn 6-tet
// mesh, CHUDWARE_SIM_THREADS=2, one process per point, peak RSS):
//
//   order  n_elems  n_dof    SparseLU        SimplicialLDLT   CholmodSupernodal
//   tet4    93750    52728   20.5 s/1.37 GB  36.5 s/0.60 GB   0.9 s/0.47 GB
//   tet10   20250    89373   OOM > 3 GB      160.8 s/1.52 GB  3.0 s/0.99 GB
//
// So against SparseLU, LDLT is the expected 2.3x memory saving on tet4 — but on a
// quadratic 3D mesh a SCALAR simplicial Cholesky is 53x slower than the supernodal
// one AND uses more memory, because its fill is not amortized into dense supernodes.
// That is why the supernodal LLT leads the ladder where SuiteSparse exists; do not
// re-order these on the "LDLT is lighter than LU" rule of thumb alone, which is true
// and yet not the binding fact here.
struct LdltFactorSolver : FactorSolver {
    Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>, Eigen::Lower, Eigen::AMDOrdering<int>> ldlt;
    bool analyze(const Eigen::SparseMatrix<double>& K) override {
        ldlt.analyzePattern(K);
        return ldlt.info() == Eigen::Success;
    }
    bool factorize(const Eigen::SparseMatrix<double>& K) override {
        ldlt.factorize(K);
        return ldlt.info() == Eigen::Success;
    }
    Eigen::VectorXd solve(const Eigen::VectorXd& ff) override {
        Eigen::VectorXd u = ldlt.solve(ff);
        if (ldlt.info() != Eigen::Success) return {};
        return u;
    }
    bool ok() const override { return ldlt.info() == Eigen::Success; }
    uint64_t factor_bytes() const override {
        if (ldlt.info() != Eigen::Success) return 0;
        const uint64_t nnz =
            static_cast<uint64_t>(ldlt.matrixL().nestedExpression().nonZeros());
        const uint64_t n = static_cast<uint64_t>(ldlt.matrixL().nestedExpression().cols());
        // L values + inner indices + outer starts + the diagonal D and permutation.
        return nnz * (sizeof(double) + sizeof(int)) + n * (2 * sizeof(int) + 2 * sizeof(double));
    }
    const char* label() const override { return "SimplicialLDLT(AMD)"; }
};

// EXPLICIT FALLBACK, taken only when LDLT reports a non-positive pivot (info() !=
// Success on a real SPD system means the reduced matrix is numerically indefinite —
// an under-constrained or near-singular model). Partial pivoting can still carry
// such a system; it just costs both triangular factors.
struct SparseLuFactorSolver : FactorSolver {
    Eigen::SparseLU<Eigen::SparseMatrix<double>> lu;
    bool analyze(const Eigen::SparseMatrix<double>& K) override {
        lu.analyzePattern(K);
        return lu.info() == Eigen::Success;
    }
    bool factorize(const Eigen::SparseMatrix<double>& K) override {
        lu.factorize(K);
        return lu.info() == Eigen::Success;
    }
    Eigen::VectorXd solve(const Eigen::VectorXd& ff) override {
        Eigen::VectorXd u = lu.solve(ff);
        if (lu.info() != Eigen::Success) return {};
        return u;
    }
    bool ok() const override { return lu.info() == Eigen::Success; }
    uint64_t factor_bytes() const override {
        if (lu.info() != Eigen::Success) return 0;
        return (static_cast<uint64_t>(lu.nnzL()) + static_cast<uint64_t>(lu.nnzU())) *
               (sizeof(double) + sizeof(int));
    }
    const char* label() const override { return "SparseLU(COLAMD)"; }
};

// DEFAULT in a build without SuiteSparse (Windows and macOS releases): the in-tree
// supernodal multifrontal LLT (supernodal_llt.h). Same strict-SPD contract as the
// CHOLMOD rung, so a refusal walks the ladder to LDLT and raises the same verdict.
// MEASURED end to end (fea_static_solve, assembly + solve + stress recovery) on a
// 6-core i7-9750H, tet10 Kuhn cantilever beam 200x20x20 mm, Windows/MSVC:
//
//    n_dof    SimplicialLDLT(AMD)   SupernodalLLT
//    19683          2.9 s               0.5 s
//   139587        278.6 s               6.3 s
//   265923         (not run)          17.6 s
//
// Displacement and stress agree to every printed digit; the equilibrium residual is
// lower on the supernodal factor.
struct SupernodalFactorSolver : FactorSolver {
    SupernodalLLT llt;
    bool analyze(const Eigen::SparseMatrix<double>& K) override { return llt.analyze(K); }
    bool factorize(const Eigen::SparseMatrix<double>& K) override { return llt.factorize(K); }
    bool refactorize(const Eigen::SparseMatrix<double>& K) override { return llt.refactorize(K); }
    Eigen::VectorXd solve(const Eigen::VectorXd& ff) override {
        Eigen::VectorXd u = ff;
        if (u.size() != llt.size() || !llt.solve_in_place(u.data())) return {};
        return u;
    }
    bool ok() const override { return llt.factored(); }
    uint64_t factor_bytes() const override { return llt.factor_bytes(); }
    const char* label() const override { return "SupernodalLLT"; }
};

#ifdef CHUDWARE_WITH_CHOLMOD
// DEFAULT wherever SuiteSparse is present, on measurement (see the table above the
// LDLT solver): supernodal LLT runs BLAS3 kernels over dense supernodes, which makes
// it 22x faster than SparseLU on tet4 and 53x faster than a scalar SimplicialLDLT on
// tet10 — and, on this box, ALSO the smallest peak of the three, because the dense
// supernodes replace a much larger scalar fill structure. CHUDWARE_FEA_SOLVER=ldlt
// forces the pure-Eigen path; CHUDWARE_FEA_ORDER selects the ordering.
struct CholmodFactorSolver : FactorSolver {
    CholmodLLT chol;
    uint64_t pattern_nnz = 0;
    bool analyze(const Eigen::SparseMatrix<double>& K) override {
        choose_cholmod_ordering(chol.cholmod(), static_cast<int>(K.rows()));
        pattern_nnz = static_cast<uint64_t>(K.nonZeros());
        chol.analyzePattern(K);
        return chol.info() == Eigen::Success;
    }
    bool factorize(const Eigen::SparseMatrix<double>& K) override {
        pattern_nnz = static_cast<uint64_t>(K.nonZeros());
        chol.factorize(K);
        return chol.info() == Eigen::Success;
    }
    Eigen::VectorXd solve(const Eigen::VectorXd& ff) override {
        Eigen::VectorXd u = chol.solve(ff);
        if (chol.info() != Eigen::Success) return {};
        return u;
    }
    bool ok() const override { return chol.info() == Eigen::Success; }
    // CHOLMOD owns its factor internally and Eigen exposes no size for it, so this is
    // an ESTIMATE, not a measurement: supernodal factors on 3D solids run several
    // times the matrix's own nonzero count. Marked as such because the factor cache
    // budgets on it.
    uint64_t factor_bytes() const override {
        return pattern_nnz * 6 * (sizeof(double) + sizeof(int));
    }
    const char* label() const override { return "CholmodSupernodalLLT"; }
};
#endif

// Which factorization to try FIRST: CHOLMOD's supernodal LLT when SuiteSparse is
// compiled in, else the in-tree one. CHUDWARE_FEA_SOLVER=supernodal|ldlt|lu|cholmod
// overrides, which is how the comparison tables above were measured.
enum class SolverKind { Ldlt, Lu, Cholmod, Supernodal };

inline SolverKind default_solver_kind() {
#ifdef CHUDWARE_WITH_CHOLMOD
    return SolverKind::Cholmod;
#else
    return SolverKind::Supernodal;
#endif
}

inline SolverKind requested_solver_kind() {
    const char* e = std::getenv("CHUDWARE_FEA_SOLVER");
    if (!e || !e[0]) return default_solver_kind();
    const std::string s = e;
    if (s == "lu" || s == "sparselu") return SolverKind::Lu;
    if (s == "ldlt" || s == "simplicial") return SolverKind::Ldlt;
    if (s == "supernodal") return SolverKind::Supernodal;
#ifdef CHUDWARE_WITH_CHOLMOD
    if (s == "cholmod" || s == "llt") return SolverKind::Cholmod;
#endif
    return default_solver_kind();
}

inline std::unique_ptr<FactorSolver> make_solver(SolverKind k) {
    switch (k) {
        case SolverKind::Lu:
            return std::unique_ptr<FactorSolver>(new SparseLuFactorSolver());
        case SolverKind::Supernodal:
            return std::unique_ptr<FactorSolver>(new SupernodalFactorSolver());
#ifdef CHUDWARE_WITH_CHOLMOD
        case SolverKind::Cholmod:
            return std::unique_ptr<FactorSolver>(new CholmodFactorSolver());
#endif
        default:
            return std::unique_ptr<FactorSolver>(new LdltFactorSolver());
    }
}

// Analyze + factorize + one solve down the ladder: the requested factorization, then
// (when that was the supernodal LLT, whose strict-SPD test rejects a near-singular
// reduced system) SimplicialLDLT, then SparseLU — whose partial pivoting is the only
// one that can carry a genuinely indefinite reduced matrix. `label` reports which
// factorization actually produced the answer, so the packet never has to guess.
//
// `spd_rejected` is the load-bearing output: the reduced stiffness of a well-posed
// linear-elastic model is SPD BY CONSTRUCTION (a sum of PSD element matrices with the
// Dirichlet rows eliminated), so a strict Cholesky refusing it is not a solver
// preference — it is the model telling us it has a (near-)zero-stiffness mode. The
// caller turns that into a warning the packet carries, because the fallback rungs
// return a FINITE, plausible-looking displacement field for such a system (measured
// on a real mesh: condition number 4e33, a rigid-body mode on three nodes that each
// touch a single tet, equilibrium residual 0.0, max_disp a believable 0.032 mm — while
// an independent SparseLU on the same matrix returned 5.2e10 mm).
inline std::unique_ptr<FactorSolver> factor_and_solve(const Eigen::SparseMatrix<double>& K,
                                                      const Eigen::VectorXd& rhs,
                                                      Eigen::VectorXd& out,
                                                      std::string& label,
                                                      bool& spd_rejected) {
    const SolverKind want = requested_solver_kind();
    spd_rejected = false;
    std::string tried;
    auto try_kind = [&](SolverKind k) -> std::unique_ptr<FactorSolver> {
        auto s = make_solver(k);
        const char* name = s->label();
        if (!s->analyze(K) || !s->factorize(K) ||
            (out = s->solve(rhs), out.size() != K.rows())) {
            if (!tried.empty()) tried += ", ";
            tried += name;  // only FAILED attempts accumulate here
            return nullptr;
        }
        return s;
    };
    if (auto s = try_kind(want)) {
        label = s->label();
        return s;
    }
    // Only a Cholesky-family leader carries the SPD verdict; a SparseLU failure is a
    // plain singular-matrix failure and is reported as such by the caller.
    if (want != SolverKind::Lu) spd_rejected = true;
    // The supernodal LLT's strict-SPD test rejects a near-singular reduced system that
    // the indefinite-tolerant LDLT still factors, so it gets the next rung.
    if (want == SolverKind::Cholmod || want == SolverKind::Supernodal) {
        if (auto s = try_kind(SolverKind::Ldlt)) {
            label = std::string(s->label()) + " (fallback after " + tried + ")";
            return s;
        }
    }
    if (want == SolverKind::Lu) {
        label.clear();
        return nullptr;
    }
    // Non-positive pivot everywhere above: only partial pivoting is left.
    if (auto s = try_kind(SolverKind::Lu)) {
        label = std::string(s->label()) + " (fallback after " + tried + ")";
        return s;
    }
    label.clear();
    return nullptr;
}

struct PreparedSystem {
    std::vector<int> reduced;
    int n_free = 0;
    int n_dof = 0;
    std::unique_ptr<FactorSolver> solver;
    mutable std::mutex solve_mtx;
    std::size_t nnz = 0;
    uint64_t factor_bytes = 0;  // measured off the factor at store time
    std::string label;
    // A cache hit re-serves the SAME matrix, so it must re-serve its verdict too.
    std::string conditioning_warning;
    size_t bytes() const {
        return reduced.capacity() * sizeof(int) +
               nnz * (sizeof(double) + sizeof(int)) +  // the retained matrix pattern
               factor_bytes + 4096;
    }
};
struct FactorCacheState {
    std::mutex mtx;
    // Eight entries at most. Keep keys and payloads in one allocation and
    // splice a hit to the front without allocating under the cache lock.
    std::list<std::pair<uint64_t, std::shared_ptr<const PreparedSystem>>> lru;
    uint64_t resident = 0;
    FeaFactorCacheStats stats;
    auto find(uint64_t key) {
        return std::find_if(lru.begin(), lru.end(), [key](const auto& e) { return e.first == key; });
    }
};
inline FactorCacheState& factor_cache_state() {
    static FactorCacheState s;
    return s;
}
// The cache is a CONVENIENCE holding memory a live solve may need, so its ceiling
// tracks the governor's live budget (which itself shrinks as other work takes RAM),
// never a fixed number.
inline uint64_t factor_cache_budget() {
    if (chudware::governor::low_memory_now()) return 0;
    const uint64_t host = chudware::governor::budget_bytes();
    if (host == UINT64_MAX) return 1024ull * 1024ull * 1024ull;
    return host / 6;
}
// Evict least-recently-used prepared systems until the cache fits `budget` (and
// entirely when the host is under memory pressure). Caller holds cs.mtx.
inline void factor_cache_trim_locked(FactorCacheState& cs, uint64_t budget) {
    while (!cs.lru.empty() && (cs.resident > budget || cs.lru.size() > 8)) {
        cs.resident -= cs.lru.back().second->bytes();
        cs.lru.pop_back();
        ++cs.stats.evictions;
    }
    cs.stats.resident_bytes = cs.resident;
}

}  // namespace fea_factor_cache_detail

using fea_factor_cache_detail::factor_and_solve;
using fea_factor_cache_detail::factor_cache_budget;
using fea_factor_cache_detail::factor_cache_state;
using fea_factor_cache_detail::factor_cache_trim_locked;
using fea_factor_cache_detail::factor_system_key;
using fea_factor_cache_detail::FactorSolver;
using fea_factor_cache_detail::make_solver;
using fea_factor_cache_detail::PreparedSystem;
using fea_factor_cache_detail::requested_solver_kind;
using fea_factor_cache_detail::SolverKind;

struct FeaKeptFactor {
    std::unique_ptr<FactorSolver> solver;
    uint64_t matrix = 0;
};
std::shared_ptr<FeaKeptFactor> make_kept_factor() { return std::make_shared<FeaKeptFactor>(); }

namespace {
// Of the whole matrix, values and pattern, and of the unknowns between which it will change.
uint64_t matrix_key(const Eigen::SparseMatrix<double>& K, const std::vector<int>& changing) {
    uint64_t h = 1469598103934665603ull;
    const auto add = [&h](const void* data, std::size_t bytes) {
        const char* at = static_cast<const char*>(data);
        for (std::size_t i = 0; i < bytes; i += 8) {
            uint64_t word = 0;
            std::memcpy(&word, at + i, std::min<std::size_t>(8, bytes - i));
            h = (h ^ word) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 32;
        }
    };
    add(K.valuePtr(), static_cast<std::size_t>(K.nonZeros()) * sizeof(double));
    add(K.innerIndexPtr(), static_cast<std::size_t>(K.nonZeros()) * sizeof(int));
    add(K.outerIndexPtr(), static_cast<std::size_t>(K.outerSize() + 1) * sizeof(int));
    add(changing.data(), changing.size() * sizeof(int));
    return h;
}
}  // namespace

FeaFactorCacheStats fea_factor_cache_stats() {
    auto& s = factor_cache_state();
    std::lock_guard<std::mutex> lk(s.mtx);
    auto out = s.stats;
    out.resident_bytes = s.resident;
    return out;
}
void fea_factor_cache_reset_stats() {
    auto& s = factor_cache_state();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.stats = FeaFactorCacheStats{};
    s.stats.resident_bytes = s.resident;
}
void fea_factor_cache_clear() {
    auto& s = factor_cache_state();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.lru.clear();
    s.resident = 0;
    s.stats.resident_bytes = 0;
}

namespace {

// One contact candidate, pre-normalized and pre-validated for the active-set loop.
// The constant part of the bolts' pull, times `by`, on the nodes that they press on.
void add_bolt_pull(const std::vector<FeaBolt>& bolts, double by, std::vector<double>& forces) {
    const auto pull = [&](const std::vector<int>& nodes, const std::vector<std::array<double, 3>>& row, double force) {
        for (std::size_t i = 0; i < nodes.size() && i < row.size(); ++i)
            for (std::size_t c = 0; c < 3; ++c) {
                const std::size_t d = static_cast<std::size_t>(nodes[i]) * 3 + c;
                if (d < forces.size()) forces[d] -= by * force * row[i][c];
            }
    };
    for (const FeaBolt& b : bolts) {
        pull(b.seat_nodes, b.seat_pull, b.preload_n);
        pull(b.nodes, b.rows[0], b.force_n);
    }
}

struct ContactPair {
    int a = 0, b = 0;
    double k = 0.0;
    double kt = 0.0;  // tangential stabilization stiffness (k * options.tangential_stabilization)
    double gap0 = 0.0;
    double area = 0.0;
    double h = 0.0;  // coarser side's element size, mm
    int group = 0;
    double n[3] = {0.0, 0.0, 1.0};
    Eigen::Vector3d support, at;          // ContactSpring's; support is a unit vector or zero
    double mu = 0.0;                      // friction coefficient
    ContactFriction friction;             // what friction does here once solved
    std::vector<std::pair<int, double>> opening;  // node, weight; ContactSpring::opening
};

// What is left of `load` after the best pushes x >= 0 in A x = load (Lawson-Hanson; the
// columns of A have length 1). When it does not settle: 0, so that nothing is refused on it, and
// `settled` turns false.
double unbalanced_by_pushes(const Eigen::MatrixXd& A, const Eigen::VectorXd& load, bool& settled) {
    std::vector<Eigen::Index> used;
    Eigen::VectorXd x = Eigen::VectorXd::Zero(A.cols()), left = load;
    for (Eigen::Index round = 0; round < 30 * A.rows(); ++round) {
        Eigen::VectorXd gain = A.transpose() * left;
        for (Eigen::Index j : used) gain(j) = 0.0;
        Eigen::Index next = 0;
        if (A.cols() == 0 || gain.maxCoeff(&next) <= 1e-9 * load.norm()) return left.norm();
        used.push_back(next);
        while (!used.empty()) {
            Eigen::MatrixXd part(A.rows(), static_cast<Eigen::Index>(used.size()));
            for (std::size_t i = 0; i < used.size(); ++i)
                part.col(static_cast<Eigen::Index>(i)) = A.col(used[i]);
            const Eigen::VectorXd best = part.colPivHouseholderQr().solve(load);
            double step = 1.0;
            for (std::size_t i = 0; i < used.size(); ++i) {
                const double now = x(used[i]), to = best(static_cast<Eigen::Index>(i));
                if (to <= 0.0) step = std::min(step, now > to ? now / (now - to) : 0.0);
            }
            std::vector<Eigen::Index> kept;
            for (std::size_t i = 0; i < used.size(); ++i) {
                double& at = x(used[i]);
                at += step * (best(static_cast<Eigen::Index>(i)) - at);
                if (at > 1e-12 * load.norm()) kept.push_back(used[i]);
                else at = 0.0;
            }
            const bool done = kept.size() == used.size();
            used.swap(kept);
            if (done) break;
        }
        left = load - A * x;
        if (left.norm() <= 1e-9 * load.norm()) return left.norm();
    }
    settled = false;
    return 0.0;
}

constexpr const char* kTipsOver =
    "fea_static: this part is not held against this load: it tips over or slides away. "
    "Contact can only push, and no pushes from the surfaces that touch it balance the load. "
    "Move the load over the seat, widen the seat, or model the bolts, fixture or bond that "
    "really hold the part.";

constexpr const char* kSlidesAway =
    "fea_static: this part is not held against this load: it slides away, tips over or lifts off. "
    "Contact can only push, and friction holds no more than its coefficient times the push. No "
    "pushes and friction forces from the surfaces that touch the part balance the load. Lower the "
    "load, press the parts together harder, or model the bolts, fixture or bond that really hold "
    "the part.";

constexpr const char* kSqueezesTooHard =
    "fea_static: this part is held against this load only if the contact squeezes it with more "
    "than 100 times the load, so its hold cannot be trusted. Give it a deeper seat, move the load "
    "closer to the seat, or model the bolts, fixture or bond that really hold the part.";

// How far the pair's two sides moved apart, all three components.
template <class Motion>
std::array<double, 3> pair_opening(const ContactPair& cp, const Motion& u) {
    std::array<double, 3> du{0.0, 0.0, 0.0};
    for (const auto& [node, weight] : cp.opening)
        for (std::size_t d = 0; d < 3; ++d)
            du[d] += weight * u[static_cast<std::size_t>(node) * 3 + d];
    return du;
}

double along_normal(const ContactPair& cp, const std::array<double, 3>& du) {
    return cp.n[0] * du[0] + cp.n[1] * du[1] + cp.n[2] * du[2];
}


// ── Process-wide heavy-solve gate ────────────────────────────────────────────────
// A direct sparse factorization is the memory peak of the whole engine. Two of them
// running at once on one host do not halve the wall time — they double the peak and
// then thrash, because the governor's budget is per-HOST and plan_for() only GRADES a
// job, it never serializes one (checked: it returns a worker count and a reservation
// and holds no lock). So a heavy solve takes this gate and parallel MCP jobs queue
// instead of competing; a light solve (interactive preview, unit test, the small legs
// of a convergence ladder) never waits behind one.
//
// Re-entrancy: the depth counter makes a nested solve on the same thread pass
// straight through, so an outer gated solve calling into this kernel again cannot
// deadlock against itself.
constexpr int kSolveGateMinFreeDof = 20000;

std::mutex& solve_gate() {
    static std::mutex m;
    return m;
}
thread_local int t_solve_gate_depth = 0;

class SolveGateLock {
public:
    explicit SolveGateLock(long n_free) {
        if (n_free < kSolveGateMinFreeDof || t_solve_gate_depth > 0) return;
        held_ = true;
        ++t_solve_gate_depth;
        if (solve_gate().try_lock()) return;
        const auto t0 = std::chrono::steady_clock::now();
        solve_gate().lock();
        waited_ms_ =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count();
    }
    ~SolveGateLock() {
        if (!held_) return;
        solve_gate().unlock();
        --t_solve_gate_depth;
    }
    SolveGateLock(const SolveGateLock&) = delete;
    SolveGateLock& operator=(const SolveGateLock&) = delete;
    double waited_ms() const { return waited_ms_; }

private:
    bool held_ = false;
    double waited_ms_ = 0.0;
};

// All forecasts below are storage bounds, not empirical RSS calibrations. Saturate
// before arithmetic overflow; the governor remains the sole budget authority.
uint64_t storage_bytes(long double bytes) {
    return bytes >= static_cast<long double>(UINT64_MAX)
               ? UINT64_MAX : static_cast<uint64_t>(std::ceil(bytes));
}

bool admit_iccg(long double additional, const char* stage, FeaStaticResult& res) {
    auto& report = res.iterative;
    report.resident_at_admission_bytes = chudware::governor::process_rss_bytes();
    report.projected_peak_bytes =
        storage_bytes(additional + report.resident_at_admission_bytes);
    report.maximum_projected_peak_bytes =
        std::max(report.maximum_projected_peak_bytes, report.projected_peak_bytes);
    report.admission_stage = stage;
    // Count ALL resident process allocations (mesh, contact candidates, caches,
    // other documents), not just this solve. Comparing that total with the live
    // available-memory envelope is intentionally conservative, never a credit.
    return chudware::governor::admit(report.projected_peak_bytes, stage, res.error);
}

// A part of a symmetric matrix that would fill it: rows diag(k) rows', one column for each spring between many nodes.
struct LowRank {
    Eigen::SparseMatrix<double> rows;
    Eigen::VectorXd k;

    bool empty() const { return k.size() == 0; }
    void add(const Eigen::VectorXd& x, Eigen::VectorXd& y) const {
        if (!empty()) y.noalias() += rows * k.cwiseProduct(rows.transpose() * x).eval();
    }
};

// Solves (K + more) x = b by conjugate gradients, with `solve_near(b, x)` for a matrix near that one. `steps` counts them.
template <class Solve>
bool solve_with(const LowRank& more, const Eigen::SparseMatrix<double>& K, const Solve& solve_near, const Eigen::VectorXd& b,
                Eigen::VectorXd& x, int threads, int& steps) {
    steps = 0;
    if (more.empty()) return solve_near(b, x);
    Eigen::VectorXd left = b, z, kp(b.size());
    if (!solve_near(left, z)) return false;
    Eigen::VectorXd p = z;
    x = Eigen::VectorXd::Zero(b.size());
    double size = left.dot(z);
    for (const double done = 1e-20 * size; std::abs(size) > done; ++steps) {
        if (!(size > 0.0) || steps == 100) return false;
        symmetric_multiply(K, p, kp, threads);
        more.add(p, kp);
        const double bend = p.dot(kp);
        if (!(bend > 0.0)) return false;
        x += (size / bend) * p;
        left -= (size / bend) * kp;
        if (!solve_near(left, z)) return false;
        const double next = left.dot(z);
        p = z + (next / size) * p;
        size = next;
    }
    return x.allFinite();
}

// Eigen's limited-memory IC keeps at most the input lower triangle (dropping by
// original column count), so its storage stays bounded whatever the ordering; it may
// shift its PRECONDITIONER, never K. AMD ordering keeps that bounded factor much
// closer to K than the mesh's natural node order: a 2 mm tet10 bracket reached the
// rounding floor in 885 iterations instead of about 1800. Neither successful IC nor
// CG certifies absence of rigid modes.
//
// A coarser model of the part (two_level.h) is a better preconditioner. On a 400 mm box tube with
// 2 mm walls and 297,600 tet10 the incomplete factor had not converged after 40 minutes. On a pin
// in a bore with 359,705 tet4 it gave up after 3936 steps while the plate still hung on weak
// springs; the coarser model takes about 30. The incomplete factor stays as the fallback.
class IccgSolver {
    Eigen::IncompleteCholesky<double, Eigen::Lower, Eigen::AMDOrdering<int>> ic_;
    bool analyzed_ = false;
    std::unique_ptr<TwoLevel> levels_;
    const std::vector<double>& points_;
    const std::vector<int>& elements_;
    const std::vector<int>& reduced_;
    int nodes_per_elem_;
    bool corners_ = false;           // levels_ has the corners as its coarser model
    bool corners_too_many_ = false;  // and their factor does not fit in memory

    void coarsen(TwoLevel::Coarse coarse, const Eigen::SparseMatrix<double>& K) {
        corners_ = coarse == TwoLevel::Coarse::Corners;
        levels_ = std::make_unique<TwoLevel>(coarse, points_, elements_, nodes_per_elem_, reduced_, K);
    }
public:
    // Keeps references to the mesh.
    IccgSolver(const std::vector<double>& points, const std::vector<int>& elements, int nodes_per_elem,
               const std::vector<int>& reduced, const Eigen::SparseMatrix<double>& K)
        : points_(points), elements_(elements), reduced_(reduced), nodes_per_elem_(nodes_per_elem) {
        coarsen(nodes_per_elem == 10 ? TwoLevel::Coarse::Corners : TwoLevel::Coarse::Groups, K);
    }

    TwoLevel* coarser() { return levels_.get(); }  // null when the last solve did without

    // `more` is what the matrix of the equations has beside K, kept out of the preconditioner.
    bool solve(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& rhs,
               Eigen::VectorXd& u, const SimCancelToken& token, FeaStaticResult& res, const LowRank& more = {}) {
        while (levels_) {
            if (iterate(K, rhs, u, token, res, true, more)) {
                res.solver = "CG(two-level)";
                res.conditioning_warning.clear();  // the coarse factorization is a strict test
                return true;
            }
            if (token && token->load(std::memory_order_relaxed)) return false;
            levels_.reset();
            res.error.clear();
            if (std::exchange(corners_too_many_, false)) coarsen(TwoLevel::Coarse::Groups, K);
        }
        res.solver = "ICCG(IncompleteCholesky,AMD)";
        return iterate(K, rhs, u, token, res, false, more);
    }

private:
    bool iterate(const Eigen::SparseMatrix<double>& K, const Eigen::VectorXd& rhs, Eigen::VectorXd& u,
                 const SimCancelToken& token, FeaStaticResult& res, bool two_level, const LowRank& more) {
        const int threads = fea_solver_threads(static_cast<long>(K.cols()));
        auto& report = res.iterative;
        report.solves.emplace_back();
        auto& step = report.solves.back();
        step.relative_residual = std::numeric_limits<double>::infinity();
        int residual_iteration = -1;
        auto cancelled = [&]() {
            return token && token->load(std::memory_order_relaxed);
        };
        auto fail = [&](const char* why) {
            if (step.iterations > 0 && residual_iteration != step.iterations &&
                u.size() == rhs.size()) {
                const double norm = rhs.stableNorm();
                Eigen::VectorXd residual = K * u - rhs;
                more.add(u, residual);
                step.relative_residual = norm > 0.0
                    ? residual.stableNorm() / norm : residual.stableNorm();
            }
            res.error = std::string("fea_static: ICCG ") + why +
                        " (iterations=" + std::to_string(step.iterations) +
                        ", limit=" + std::to_string(report.iteration_limit) + ")";
            return false;
        };
        if (cancelled()) return fail("cancelled");
        for (int col = 0; col < K.cols(); ++col) {
            if (!(K.coeff(col, col) > 0.0)) return fail("non-positive diagonal");
            for (Eigen::SparseMatrix<double>::InnerIterator it(K, col); it; ++it)
                if (!std::isfinite(it.value())) return fail("non-finite matrix");
            if ((col & 1023) == 0 && cancelled()) return fail("cancelled");
        }
        // Recheck the live budget after assembly / waiting for the solve gate and
        // on every contact numeric update. K, the contact base values and any previous
        // IC factor are already in process RSS; forecast what the factorization and CG
        // allocate on top of them (iccg_storage's `solve` phases).
        const IccgStorage storage = two_level ? two_level_storage(K.nonZeros(), K.rows(), 0, 0)
                                              : iccg_storage(K.nonZeros(), K.rows(), 0, 0);
        if (!admit_iccg(kIccgMargin * storage.solve,
                        two_level ? "two-level numeric update (storage bound)"
                                  : "ICCG numeric update (storage bound)", res))
            return false;
        // MUST refresh numerics on EVERY contact active-set matrix. Both are
        // synchronous; cancellation is checked immediately around them.
        if (two_level) {
            const auto fits = [&](uint64_t bytes) {
                const bool fit = admit_iccg(kIccgMargin * (static_cast<long double>(bytes) +
                                                           static_cast<long double>(K.rows()) * 24 * sizeof(double)),
                                            "two-level coarse factorization", res);
                corners_too_many_ = !fit && corners_;
                return fit;
            };
            if (!levels_->update(K, threads, fits)) return fail("coarse factorization failed");
        } else {
            if (!analyzed_) {
                ic_.analyzePattern(K);
                analyzed_ = true;
            }
            if (cancelled()) return fail("cancelled");
            ic_.factorize(K);
            if (ic_.info() != Eigen::Success) return fail("incomplete Cholesky failed");
        }
        if (cancelled()) return fail("cancelled");
        const auto precondition = [&](const Eigen::VectorXd& from, Eigen::VectorXd& to) {
            if (two_level) levels_->apply(K, from, to);
            else to = ic_.solve(from);
        };
        const double rhs_norm = rhs.stableNorm();
        if (!std::isfinite(rhs_norm)) return fail("non-finite right-hand side norm");
        u = Eigen::VectorXd::Zero(rhs.size());
        Eigen::VectorXd r = rhs, z(rhs.size()), p(rhs.size()), ap(rhs.size()), truth(rhs.size());
        auto true_residual = [&]() {
            symmetric_multiply(K, u, truth, threads);
            more.add(u, truth);
            truth -= rhs;
            step.relative_residual = rhs_norm > 0.0
                ? truth.stableNorm() / rhs_norm : truth.stableNorm();
            residual_iteration = step.iterations;
            return std::isfinite(step.relative_residual) && u.allFinite();
        };
        if (rhs_norm == 0.0) {
            step.converged = true_residual() && step.relative_residual == 0.0;
            return step.converged || fail("non-finite zero-load solution");
        }
        step.relative_residual = 1.0;  // u=0, nonzero RHS
        residual_iteration = 0;
        precondition(r, z);
        double rz = r.dot(z);
        if (!z.allFinite() || !std::isfinite(rz) || rz <= 0.0)
            return fail("non-positive preconditioned residual");
        p = z;
        double best = 1.0;
        int stale = 0;
        // CG minimises the energy norm of the error, not the residual: on stiff thin
        // parts the residual first GROWS for hundreds of iterations (a 2 mm bracket
        // peaked at 26x the load before converging). Stagnation is judged only once
        // the residual has fallen below the load; that early phase may use half
        // of the iteration budget (the 2 mm bracket fell below the load after ~1000
        // iterations at 0.8 mm and ~1850 at 0.6 mm: the climb grows with refinement).
        //
        // Once descending, the residual still is not monotone: it plateaus and climbs
        // between descents while the energy-norm error keeps falling. A 0.6 mm mesh of a
        // 2 mm L-bracket (366k tet10) sat between 1.6e-2 and 5e-2 for 700 iterations
        // from iteration 2784, was declared stagnant at 3296 by a fixed 16-checkpoint
        // window, and converged to the rounding floor at 4800 when left to run. So the
        // window grows with the work done: no new best for 512 iterations or half the
        // iterations so far, whichever is longer. The iteration limit still bounds it.
        bool descending = false;
        const int climb_limit = std::max(512, report.iteration_limit / 2);
        // ||K*u - f|| cannot be evaluated more accurately than the rounding of K*u
        // itself, eps*|| |K||u| ||. On a stiff part that exceeds 1e-10*||f|| (6e-10
        // on the bracket above), so no double-precision solution, direct or
        // iterative, could show the nominal tolerance: accept at that floor when it
        // is the larger, and report it.
        Eigen::VectorXd magnitude(rhs.size());
        auto attainable_floor = [&]() {
            magnitude.setZero();
            for (int col = 0; col < K.cols(); ++col) {
                const double uc = std::abs(u[col]);
                for (Eigen::SparseMatrix<double>::InnerIterator it(K, col); it; ++it)
                    magnitude[it.row()] += std::abs(it.value()) * uc;
            }
            return std::numeric_limits<double>::epsilon() * magnitude.stableNorm() / rhs_norm;
        };
        for (int i = 0; i < report.iteration_limit; ++i) {
            if (cancelled()) return fail("cancelled");
            symmetric_multiply(K, p, ap, threads);
            more.add(p, ap);
            const double curvature = p.dot(ap);
            if (!ap.allFinite() || !std::isfinite(curvature) || curvature <= 0.0) {
                return fail("negative or zero curvature (indefinite/singular system)");
            }
            const double alpha = rz / curvature;
            if (!std::isfinite(alpha)) return fail("non-finite step");
            u.noalias() += alpha * p;
            r.noalias() -= alpha * ap;
            ++step.iterations;
            ++report.total_iterations;
            const double recursive = r.stableNorm() / rhs_norm;
            if (!std::isfinite(recursive) || !u.allFinite())
                return fail("non-finite iterate");
            // Independently check acceptance; periodically replace drifted residuals
            // and restart the direction, never accept a relaxed/degraded threshold.
            const bool checkpoint = recursive <= report.tolerance ||
                                    step.iterations % 32 == 0 ||
                                    step.iterations == report.iteration_limit;
            bool restart = false;
            // A two-level step costs six products with K, this check two. It only accepts: a
            // restart every few steps near the rounding floor would never get below it.
            if (two_level && descending && !checkpoint && step.iterations % 8 == 0) {
                if (!true_residual()) return fail("non-finite true residual");
                const double floor = attainable_floor();
                if (step.relative_residual <= floor) {
                    step.attained_floor = floor;
                    step.converged = true;
                    return true;
                }
            }
            if (checkpoint) {
                if (!true_residual()) return fail("non-finite true residual");
                if (cancelled()) return fail("cancelled");
                if (step.relative_residual <= report.tolerance) {
                    step.converged = true;
                    return true;
                }
                if (descending) {  // one extra |K|*|u| product per checkpoint
                    const double floor = attainable_floor();
                    if (step.relative_residual <= floor) {
                        step.attained_floor = floor;
                        step.converged = true;
                        return true;
                    }
                }
                if (step.relative_residual < best * (1.0 - 64 * std::numeric_limits<double>::epsilon())) {
                    best = step.relative_residual;
                    stale = 0;
                    descending = descending || best < 1.0;
                } else if (descending ? ++stale >= std::max(16, step.iterations / 64)
                                      : step.iterations >= climb_limit) {
                    return fail("stagnated without satisfying true residual tolerance");
                }
                // Preserve conjugacy unless the recursively updated residual has
                // actually drifted; blind periodic restarts can stall elastic modes.
                ap = truth + r;  // residual drift; previous K*p is no longer needed
                restart = ap.stableNorm() > 0.1 * r.stableNorm();
                if (restart) r = -truth;
            }
            if (step.iterations == report.iteration_limit)
                return fail("iteration limit reached");
            if (cancelled()) return fail("cancelled");
            precondition(r, z);
            if (cancelled()) return fail("cancelled");
            const double next_rz = r.dot(z);
            if (!z.allFinite() || !std::isfinite(next_rz) || next_rz <= 0.0) {
                return fail("non-positive preconditioned residual");
            }
            if (restart) p = z;
            else p = z + (next_rz / rz) * p;
            rz = next_rz;
        }
        return fail("iteration limit reached");
    }
};

}  // namespace

// The single implementation behind fea_static_solve (contact_springs empty — every
// existing caller, parity path untouched), fea_static_solve_contact (non-empty,
// which switches the solve into the active-set loop and fills *contact_report) and
// fea_static_solve_plastic (plasticity->enabled, which replaces the single
// factorization with an incremental Newton-Raphson load-stepping loop and runs the
// active-set loop inside each increment).
static FeaStaticResult solve_impl(const std::vector<double>& points,
                                 const std::vector<int>& tets,
                                 double E_mpa, double nu, double yield_mpa,
                                 const std::vector<int>& fixed_nodes,
                                 const std::vector<double>& nodal_forces,
                                 int nodes_per_elem,
                                 const std::vector<BondSpring>& bond_springs,
                                 const std::vector<ContactSpring>& contact_springs,
                                 const FeaContactOptions& contact_options,
                                 FeaContactReport* contact_report,
                                 const FeaPlasticity* plasticity,
                                 FeaPlasticReport* plastic_report,
                                 const SimCancelToken& cancel_token,
                                 const FeaMaterials& materials,
                                 const std::vector<int>& roller_dofs,
                                 const std::vector<FeaBolt>& bolts = {},
                                 const SteadyLoad* pressed = nullptr) {
    FeaProf prof;
    FeaStaticResult res;
    const bool iterative = fea_static_uses_iccg();
    if (iterative) {
        res.solver = "ICCG(IncompleteCholesky,AMD)";
        res.iterative.iteration_limit = t_iteration_limit;
        if (const char* value = std::getenv("CHUDWARE_FEA_ICCG_MAX_ITERATIONS")) {
            char* end = nullptr;
            const long limit = std::strtol(value, &end, 10);
            if (end == value || *end || limit < 1 || limit > 1000000) {
                res.error = "fea_static: CHUDWARE_FEA_ICCG_MAX_ITERATIONS must be an integer in [1,1000000]";
                return res;
            }
            res.iterative.iteration_limit = static_cast<int>(limit);
        }
        if (plasticity && plasticity->enabled) {
            res.error = "fea_static: ICCG supports linear elasticity and penalty contact only; plasticity is unsupported";
            return res;
        }
        res.conditioning_warning =
            "ICCG convergence checks the loaded equations, not positive definiteness "
            "or engineering validity. Incomplete Cholesky may shift its preconditioner "
            "(never the physical stiffness); unexcited rigid/near-zero modes can "
            "remain undetected. Existing fixture, contact, equilibrium and stabilizer "
            "acceptance still applies.";
    }
    if (points.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
        tets.size() / static_cast<size_t>(std::max(1, nodes_per_elem)) >
            static_cast<size_t>(std::numeric_limits<int>::max())) {
        res.error = "fea_static: mesh exceeds the 32-bit DOF/element index limit";
        return res;
    }
    const int n_nodes = static_cast<int>(points.size() / 3);
    auto cancelled = [&]() {
        return cancel_token && cancel_token->load(std::memory_order_relaxed);
    };
    auto cancel_result = [&]() {
        res.error = "fea_static: cancelled";
        return res;
    };
    if (cancelled()) return cancel_result();
    const int n_dof = n_nodes * 3;
    res.n_dof = n_dof;
    if (n_nodes == 0 || tets.empty()) {
        res.error = "fea_static: empty mesh";
        return res;
    }
    if (points.size() % 3 != 0) {
        res.error = "fea_static: points length must be divisible by 3";
        return res;
    }
    if (nodal_forces.size() != points.size()) {
        res.error = "fea_static: nodal_forces length must be n_nodes*3";
        return res;
    }
    if (nodes_per_elem != 4 && nodes_per_elem != 10 && nodes_per_elem != 8) {
        res.error = "fea_static: nodes_per_elem must be 4 (tet4), 10 (tet10) or 8 (hex8)";
        return res;
    }
    if (tets.size() % static_cast<size_t>(nodes_per_elem) != 0) {
        res.error = "fea_static: tets length must be divisible by nodes_per_elem";
        return res;
    }
    if (iterative) {
        // Before ANY large solver allocation: duplicate node adjacency (npe^2
        // per element, four per spring), compact adjacency at most as large, two
        // int64 offset arrays, maps/flags and contact working copies. No matrix
        // or incomplete factor is allocated to discover whether it fits.
        const long double nodes = points.size() / 3;
        long double extras = static_cast<long double>(bond_springs.size());
        long double openings = 0;
        for (const ContactSpring& s : contact_springs) {
            const long double n = std::max<std::size_t>(s.opening.size(), 2);
            extras += n * (n - 1) / 2;
            openings += n;
        }
        for (const FeaBolt& b : bolts)
            extras += static_cast<long double>(b.in_matrix().nodes.size()) * b.in_matrix().nodes.size() / 2;
        const long double slots = static_cast<long double>(tets.size()) *
                                  nodes_per_elem + 4 * extras;
        const long double workspace = 2 * slots * sizeof(int) +
            nodes * (2 * sizeof(int64_t) + 12 * sizeof(int)) +
            extras * 4 * sizeof(int) +
            contact_springs.size() * 2.0L * sizeof(ContactPair) +
            openings * sizeof(std::pair<int, double>) + (32ull << 20);
        if (!admit_iccg(workspace, "ICCG pattern workspace (storage bound)", res))
            return res;
    }
    const bool heterogeneous = !materials.materials.empty();
    const std::size_t elem_count = tets.size() / static_cast<std::size_t>(nodes_per_elem);
    if ((!heterogeneous && !materials.elem_material.empty()) ||
        (heterogeneous && materials.elem_material.size() != elem_count)) {
        res.error = "fea_static: material index map must match the element count "
                    "(and be empty for scalar material)";
        return res;
    }
    if (materials.materials.size() >
        static_cast<std::size_t>(std::numeric_limits<uint16_t>::max()) + 1) {
        res.error = "fea_static: material table exceeds the uint16 index capacity";
        return res;
    }
    const std::vector<double>& held_heat = materials.held_heat_mpa;
    if (!held_heat.empty() && (nodes_per_elem == 8 || held_heat.size() != 4 * elem_count ||
                               !std::all_of(held_heat.begin(), held_heat.end(), [](double p) { return std::isfinite(p); }))) {
        res.error = "fea_static: heat needs four finite values for each tetrahedron";
        return res;
    }
    for (uint16_t index : materials.elem_material) {
        if (static_cast<std::size_t>(index) >= materials.materials.size()) {
            res.error = "fea_static: element material index out of range";
            return res;
        }
    }
    // Elasticity is computed once per material, not once per element/Gauss point.
    struct MaterialElasticity {
        Eigen::Matrix<double, 6, 6> C;
        double mu;
        double yield_mpa;
        bool directional = false;  // judged by its own strengths (shaken_directions.h), not here
    };
    std::vector<MaterialElasticity> elastic(heterogeneous ? materials.materials.size() : 1);
    for (std::size_t i = 0; i < elastic.size(); ++i) {
        const FeaMaterial material =
            heterogeneous ? materials.materials[i] : FeaMaterial{E_mpa, nu, yield_mpa};
        if (!std::isfinite(material.E_mpa) || material.E_mpa <= 0.0 ||
            !std::isfinite(material.nu) || material.nu <= -1.0 || material.nu >= 0.5) {
            res.error = "fea_static: material requires E>0 and -1<nu<0.5";
            return res;
        }
        if (!std::isfinite(material.yield_mpa) || material.yield_mpa <= 0.0) {
            res.error = "fea_static: yield strength must be finite and > 0";
            return res;
        }
        double lam;
        lame(material.E_mpa, material.nu, lam, elastic[i].mu);
        elastic[i].C = material.stiffness_mpa ? Eigen::Matrix<double, 6, 6>(Eigen::Map<const Eigen::Matrix<double, 6, 6>>(material.stiffness_mpa->data()))
                                              : elasticity(lam, elastic[i].mu);
        elastic[i].directional = material.stiffness_mpa != nullptr;
        if (elastic[i].directional && plasticity) {
            res.error = "fea_static: a material that is stiffer in some directions cannot yield here";
            return res;
        }
        elastic[i].yield_mpa = material.yield_mpa;
        if (!elastic[i].C.allFinite()) {
            res.error = "fea_static: material constants overflowed";
            return res;
        }
    }
    auto element_material = [&](int e) -> const MaterialElasticity& {
        return elastic[heterogeneous ? materials.elem_material[static_cast<std::size_t>(e)] : 0];
    };
    for (double x : points) {
        if (!std::isfinite(x)) {
            res.error = "fea_static: mesh coordinates must be finite";
            return res;
        }
    }
    for (double x : nodal_forces) {
        if (!std::isfinite(x)) {
            res.error = "fea_static: nodal forces must be finite";
            return res;
        }
    }
    const bool tet10 = (nodes_per_elem == 10);
    const bool hex8 = (nodes_per_elem == 8);
    const int stride = nodes_per_elem;
    for (int nid : tets) {
        if (nid < 0 || nid >= n_nodes) {
            res.error = "fea_static: tet node index out of range";
            return res;
        }
    }
    for (int nid : fixed_nodes) {
        if (nid < 0 || nid >= n_nodes) {
            res.error = "fea_static: fixed node index out of range";
            return res;
        }
    }
    for (int d : roller_dofs) {
        if (d < 0 || d >= 3 * n_nodes) {
            res.error = "fea_static: roller DOF index out of range";
            return res;
        }
    }
    for (const BondSpring& s : bond_springs) {
        if (s.a < 0 || s.a >= n_nodes || s.b < 0 || s.b >= n_nodes || s.a == s.b ||
            !s.valid()) {
            res.error = "fea_static: invalid bond spring";
            return res;
        }
    }
    for (const FeaBolt& b : bolts) {
        bool valid = !b.nodes.empty() && std::isfinite(b.force_n) && std::isfinite(b.preload_n) &&
                     b.seat_pull.size() == b.seat_nodes.size() && std::isfinite(b.k_axial) &&
                     b.k_axial >= 0.0 && std::isfinite(b.k_side) && b.k_side >= 0.0 && std::isfinite(b.k_bend) &&
                     b.k_bend >= 0.0 && std::isfinite(b.k_twist) && b.k_twist >= 0.0;
        for (const auto& row : b.rows) valid = valid && row.size() == b.nodes.size();
        for (int nid : b.nodes) valid = valid && nid >= 0 && nid < n_nodes;
        for (int nid : b.seat_nodes) valid = valid && nid >= 0 && nid < n_nodes;
        if (!valid) {
            res.error = "fea_static: invalid bolt";
            return res;
        }
    }
    // Contact candidates: validated and normalized up front so the active-set loop below
    // never has to defend itself, and so a bad pair is a refusal rather than a silently
    // dropped contact (a missing pair is a missing load path, i.e. a wrong answer).
    std::vector<ContactPair> pairs;
    const bool contact_mode = !contact_springs.empty();
    const bool frictional = std::any_of(contact_springs.begin(), contact_springs.end(),
                                        [](const ContactSpring& s) { return s.friction != 0.0; });
    if (contact_report) *contact_report = FeaContactReport{};
    if (contact_mode) {
        if (contact_options.max_iterations < 1) {
            res.error = "fea_static: contact max_iterations must be >= 1";
            return res;
        }
        if (!std::isfinite(contact_options.tangential_stabilization) ||
            contact_options.tangential_stabilization < 0.0 ||
            contact_options.tangential_stabilization > 1.0) {
            res.error = "fea_static: contact tangential_stabilization must be in [0, 1]";
            return res;
        }
        if (frictional && plasticity && plasticity->enabled) {
            res.error = "fea_static: friction between touching parts cannot be combined with "
                        "plasticity yet. Solve without one of them.";
            return res;
        }
        pairs.reserve(contact_springs.size());
        for (const ContactSpring& s : contact_springs) {
            const double nx = s.normal[0], ny = s.normal[1], nz = s.normal[2];
            const double len = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (s.a < 0 || s.a >= n_nodes || s.b < 0 || s.b >= n_nodes || s.a == s.b ||
                !std::isfinite(s.k) || s.k <= 0.0 || !std::isfinite(s.gap0_mm) ||
                !std::isfinite(s.area_mm2) || s.area_mm2 < 0.0 || !std::isfinite(len) ||
                len <= 1e-12 || !std::isfinite(s.friction) || s.friction < 0.0) {
                res.error = "fea_static: invalid contact spring";
                return res;
            }
            ContactPair p;
            p.a = s.a;
            p.b = s.b;
            p.k = s.k;
            // Friction, or the lack of it, is modelled then; nothing made up helps out.
            p.kt = frictional ? 0.0 : s.k * contact_options.tangential_stabilization;
            p.mu = s.friction;
            p.gap0 = s.gap0_mm;
            p.area = s.area_mm2;
            p.h = s.h_mm;
            p.group = s.group;
            p.n[0] = nx / len;
            p.n[1] = ny / len;
            p.n[2] = nz / len;
            p.support = {p.n[0], p.n[1], p.n[2]};
            if (s.support) p.support = {(*s.support)[0], (*s.support)[1], (*s.support)[2]};
            p.at = Eigen::Vector3d::Map(s.at ? s.at->data() : &points[static_cast<std::size_t>(s.a) * 3]);
            p.opening = s.opening;
            if (p.opening.empty()) p.opening = {{s.a, -1.0}, {s.b, 1.0}};
            for (const auto& [node, weight] : p.opening)
                if (node < 0 || node >= n_nodes || !std::isfinite(weight)) {
                    res.error = "fea_static: invalid contact spring";
                    return res;
                }
            pairs.push_back(std::move(p));
        }
        if (contact_report) {
            contact_report->candidate_pairs = static_cast<int>(pairs.size());
            contact_report->tangential_stabilization =
                frictional ? 0.0 : contact_options.tangential_stabilization;
        }
    }
    // Plasticity options: validated up front for the same reason the contact springs
    // are — a silently ignored material law is a wrong answer wearing a right label.
    const bool plastic_mode = plasticity && plasticity->enabled;
    if (plastic_report) *plastic_report = FeaPlasticReport{};
    double plastic_yield = elastic[0].yield_mpa;
    double plastic_hardening = 0.0;
    int plastic_increments = 1;
    double plastic_tol = 1e-3;
    if (plastic_mode) {
        if (!heterogeneous && plasticity->yield_mpa > 0.0)
            plastic_yield = plasticity->yield_mpa;
        elastic[0].yield_mpa = plastic_yield;  // the shown stress and the safety factors follow the same limit
        plastic_hardening = plasticity->hardening_mpa;
        plastic_increments = plasticity->max_increments;
        plastic_tol = plasticity->tol;
        if (!std::isfinite(plastic_yield) || plastic_yield <= 0.0) {
            res.error = "fea_static: plasticity yield_mpa must be finite and > 0";
            return res;
        }
        if (!std::isfinite(plastic_hardening) || plastic_hardening < 0.0) {
            res.error =
                "fea_static: plasticity hardening_mpa is the rise of stress per plastic strain in MPa and "
                "must be finite and >= 0 (0 = perfectly plastic)";
            return res;
        }
        if (plastic_increments < 1 || plastic_increments > 1000) {
            res.error =
                "fea_static: plasticity max_increments must be from 1 through 1000";
            return res;
        }
        if (!std::isfinite(plastic_tol) || plastic_tol <= 0.0 || plastic_tol >= 1.0) {
            res.error =
                "fea_static: plasticity tol is a relative residual tolerance and must "
                "be in (0, 1)";
            return res;
        }
        if (plastic_report) {
            plastic_report->enabled = true;
        }
    }

    auto node_pt = [&](int nid) {
        return Eigen::Vector3d(points[nid * 3], points[nid * 3 + 1], points[nid * 3 + 2]);
    };
    const int n_tets = static_cast<int>(tets.size() / stride);
    const TetGauss4 gauss;
    // ── The plastic state, and the one place stress is formed from strain ────
    // eps_p / eq_plastic hold the CONVERGED state of the last committed load
    // increment, one entry per (element, Gauss point). They stay empty on an elastic
    // run, and `plastic_stress` then degenerates to C*eps — so the reaction pass and
    // the stress recovery below are the same code for both material laws, and an
    // elastic result is bit-identical to what it was before plasticity existed.
    const int plastic_ngp = plastic_gauss_count(nodes_per_elem);
    std::vector<double> eps_p;
    std::vector<double> eq_plastic;
    std::vector<double> gp_volume;  // integration weight per Gauss point, mm^3
    auto plastic_stress = [&](int e, int g, const Eigen::Matrix<double, 6, 1>& eps) {
        const auto& C = element_material(e).C;
        if (eps_p.empty()) return Eigen::Matrix<double, 6, 1>(C * eps);
        const double* ep =
            &eps_p[(static_cast<std::size_t>(e) * plastic_ngp + g) * 6];
        Eigen::Matrix<double, 6, 1> pl;
        for (int i = 0; i < 6; ++i) pl(i) = ep[i];
        return Eigen::Matrix<double, 6, 1>(C * (eps - pl));
    };
    // Validate every element before assembly. Silently skipping one bad element changes the
    // domain and can leave a plausible-looking solution on only part of the requested mesh.
    for (int e = 0; e < n_tets; ++e) {
        bool valid = true;
        if (hex8) {
            const HexGauss8 hg;
            std::array<Eigen::Vector3d, 8> ep;
            for (int j = 0; j < 8; ++j) ep[j] = node_pt(tets[e * 8 + j]);
            double sign = 0.0;
            for (int g = 0; g < 8; ++g) {
                Eigen::Matrix<double, 6, 24> B;
                double detJ = 0.0;
                if (!hex8_B_at(ep, hg.pt[g][0], hg.pt[g][1],
                               hg.pt[g][2], B, detJ) ||
                    !std::isfinite(detJ) ||
                    (sign != 0.0 && detJ * sign <= 0.0)) {
                    valid = false;
                    break;
                }
                sign = detJ;
            }
        } else if (tet10) {
            std::array<Eigen::Vector3d, 10> ep;
            for (int j = 0; j < 10; ++j) ep[j] = node_pt(tets[e * 10 + j]);
            // Integration points alone miss folds near edges and corners.
            const double* nodes[10];
            for (int j = 0; j < 10; ++j) nodes[j] = ep[j].data();
            valid = tet10_jacobian_certified(nodes, 0.0);
        } else {
            std::array<Eigen::Vector3d, 4> ep;
            for (int j = 0; j < 4; ++j) ep[j] = node_pt(tets[e * 4 + j]);
            Eigen::Matrix<double, 6, 12> B;
            double vol = 0.0;
            valid = tet4_B(ep, B, vol) && std::isfinite(vol);
        }
        if (!valid) {
            res.error = "fea_static: degenerate or inverted element " + std::to_string(e);
            return res;
        }
        if ((e & 255) == 0 && cancelled()) return cancel_result();
    }

    // Fixed-DOF mask + reduced (free) DOF numbering: dof -> reduced index, or -1 if fixed.
    // tet10/hex8: try prepared-system cache first (load-only repeats skip assembly+factorize).
    // tet4 is never cached: its studies are the cheap legs of a convergence ladder, where a
    // retained factor would hold memory the NEXT, finer leg needs.
    std::shared_ptr<const PreparedSystem> prepared;
    // Contact bypasses the cache entirely: the active set changes K every iteration, and
    // the cache key cannot see an active set (it would serve a stale contact state). So
    // does plasticity — the tangent changes with the material state at every Newton
    // iteration, and the key cannot see a state either. Material tables also bypass
    // this scalar-material key so changing an assignment cannot reuse stale stiffness.
    // ICCG deliberately retains no prepared system: residual verification needs
    // K, whereas this cache retains direct factors only. Never borrow a direct
    // entry or hide an extra stiffness copy inside its factor accounting.
    const bool use_factor_cache =
        (tet10 || hex8) && !contact_mode && !plastic_mode && !heterogeneous && !iterative;
    uint64_t sys_key = 0;
    if (use_factor_cache) {
        sys_key = factor_system_key(points, tets, E_mpa, nu, fixed_nodes, nodes_per_elem,
                                    bond_springs, roller_dofs);
        const uint64_t budget = factor_cache_budget();
        auto& cs = factor_cache_state();
        std::lock_guard<std::mutex> lk(cs.mtx);
        auto it = cs.find(sys_key);
        if (it != cs.lru.end()) {
            prepared = it->second;
            cs.lru.splice(cs.lru.begin(), cs.lru, it);
            ++cs.stats.hits;
            res.factor_cache_hit = true;
            prof.note("factor-cache HIT (skip assemble/analyze/factorize)");
        } else {
            ++cs.stats.misses;
            prof.note("factor-cache MISS");
        }
        // The governor's budget is recomputed live, so a cache that fitted when it was
        // filled can be over budget now (another study, the GUI, a build). Trim on every
        // lookup, not only on store.
        factor_cache_trim_locked(cs, budget);
    }

    std::vector<int> reduced;
    int n_free = 0;
    Eigen::VectorXd uf;
    bool solved = false;
    std::vector<double> movement_rate, movement_rate_start;  // per load, for FeaContactOptions::stress_rate
    // Final active set of the contact loop (empty unless contact_mode) — the reaction
    // and report passes below read it, so it outlives the solve branch.
    std::vector<char> contact_active;

    // Roller / symmetry DOFs. The stiffness is assembled in 3x3 node blocks, so a
    // node is either wholly free or wholly eliminated; a roller node stays free and
    // each held DOF is enforced exactly afterwards: its row and column of Kff are
    // zeroed, its diagonal set to a representative stiffness and its load to zero,
    // so the solve returns u = 0 there and the other two DOFs slide freely.
    std::vector<char> roller(static_cast<std::size_t>(n_dof), 0);
    for (int d : roller_dofs) roller[static_cast<std::size_t>(d)] = 1;
    // Once `uf` is known: the load factor at which the part buckles, with the factor or the coarser model that the solve just used.
    // And what its own movement does to how it carries the load: `solve` gives K^-1 r.
    const auto find_limits = [&](const std::vector<int>& dofs, const std::function<Eigen::VectorXd(const Eigen::VectorXd&)>& solve, const auto&... by) {
        if (!pressed || !tet10) return;
        std::vector<int> free = dofs;
        for (int d : roller_dofs) free[static_cast<std::size_t>(d)] = -1;
        std::vector<double> moved(static_cast<std::size_t>(n_dof), 0.0);
        for (int d = 0; d < n_dof; ++d)
            if (free[d] >= 0) moved[d] = uf(free[d]);
        const auto stiffness = [&](int e) { return element_material(e).C; };
        const int nthreads = fea_solver_threads(n_free);
        if (pressed->reverses && pressed->held_heat_mpa.empty()) {
            SteadyLoad back = *pressed;
            for (double& f : back.nodal_forces) f = -f;
            for (FeaPressureFacet& facet : back.pressure) facet.mpa = -facet.mpa;
            for (LeverArm& arm : back.arms) arm.stiffness = -arm.stiffness;
            std::vector<double> other_way = moved;
            for (double& u : other_way) u = -u;
            res.buckles_reversed = PressedPart(points, tets, free, n_free, back, stiffness, other_way, nthreads).buckles_at(by..., cancelled);
        }
        const PressedPart part(points, tets, free, n_free, *pressed, stiffness, moved, nthreads);
        res.buckles_at = part.buckles_at(by..., cancelled);
        prof.mark("buckling check");
        if (cancelled()) return;
        res.large = large_movement(points, tets, free, n_free, pressed->nodal_forces, stiffness, moved, solve, nthreads, pressed->held_heat_mpa);
        // One shape is not enough for a part that moves much, and gives no stress. The whole balance does not settle for an arm that bends far without
        // a support to pull on.
        const bool hard = pressed_hard(res.buckles_at);
        if (hard || (res.large && std::abs(res.large->share - 1.0) > 0.02)) {
            const double load_n = load_besides_heat(points, tets, pressed->nodal_forces, pressed->held_heat_mpa);
            if (hard || res.large->share > 1.0 || 0.5 * sum_of_forces(res.large->held_force_n) > load_n) {
                Eigen::VectorXd start = uf;
                for (int d = 0; d < n_dof; ++d)
                    if (res.large && !res.large->more_mm.empty() && free[d] >= 0) start(free[d]) += res.large->more_mm[static_cast<std::size_t>(d)];
                const auto joints = [&](const Eigen::VectorXd& u) {
                    Eigen::VectorXd out = Eigen::VectorXd::Zero(n_free);
                    for (const BondSpring& s : bond_springs)
                        s.stiffness([&](int row, int i, int column, int j, double k) {
                            const int at = free[static_cast<std::size_t>(3 * row + i)], by = free[static_cast<std::size_t>(3 * column + j)];
                            if (at >= 0 && by >= 0) out(at) += k * (u(by) - uf(by));
                        });
                    return out;
                };
                if (auto whole = solved_large_movement(points, tets, free, n_free, stiffness, uf, joints, true, solve, {}, pressed->held_heat_mpa, load_n, nthreads, start))
                    res.large = std::move(whole);
            }
        }
        prof.mark("large-movement check");
    };
    if (prepared) {
        // ── Cache hit: only rebuild RHS and back-substitute ──────────────────
        const auto& dofs = prepared->reduced;
        n_free = prepared->n_free;
        prof.mark("setup+dof-map");
        Eigen::VectorXd ff(n_free);
        for (int d = 0; d < n_dof; ++d)
            if (dofs[d] >= 0) ff(dofs[d]) = roller[d] ? 0.0 : nodal_forces[d];
        if (!(ff.squaredNorm() > 0.0)) {
            res.error = "fea_static: no non-zero force acts on a free DOF";
            return res;
        }
        if (cancelled()) return cancel_result();
        prof.mark("build-rhs-only");
        const int nthreads = fea_solver_threads(n_free);
        apply_solver_thread_cap(nthreads);
        {
            std::lock_guard<std::mutex> solve_lock(prepared->solve_mtx);
            uf = prepared->solver->solve(ff);
            const auto again = [&](const Eigen::VectorXd& r) { return Eigen::VectorXd(prepared->solver->solve(r)); };
            if (uf.size() == n_free) find_limits(dofs, again, again);
        }
        if (uf.size() == n_free) {
            solved = true;
            res.solver = prepared->label;
            res.conditioning_warning = prepared->conditioning_warning;
            prof.mark("factor-cache back-substitute");
        } else {
            // Stale/failed factor — fall through to full path.
            prepared.reset();
            res.factor_cache_hit = false;
            res.solver.clear();
            prof.note("factor-cache solve failed; rebuilding");
        }
    }

    if (!prepared) {
        std::vector<char> fixed(n_dof, 0);
        for (int nid : fixed_nodes)
            if (nid >= 0 && nid < n_nodes)
                for (int k = 0; k < 3; ++k) fixed[nid * 3 + k] = 1;
        // A node no element and no spring references has NO stiffness: its rows in the
        // reduced system are exactly zero, which makes the matrix singular however it
        // is factored. Eliminating such a node is exact rather than an approximation —
        // nothing couples it, so it cannot influence any other DOF — and it is
        // necessary in practice: the mesher dissolves hanging elements but must keep
        // node numbering 1:1 with the polymesh mesh the adaptive route refines
        // through, so a repaired mesh can carry a few unreferenced nodes.
        //
        // A LOAD on such a node is a different matter: it is a force applied to
        // nothing, and silently dropping it would quietly change the problem, so that
        // refuses.
        {
            std::vector<char> referenced(static_cast<std::size_t>(n_nodes), 0);
            for (int nid : tets)
                if (nid >= 0 && nid < n_nodes) referenced[static_cast<std::size_t>(nid)] = 1;
            for (const BondSpring& s : bond_springs) {
                if (s.a >= 0 && s.a < n_nodes) referenced[static_cast<std::size_t>(s.a)] = 1;
                if (s.b >= 0 && s.b < n_nodes) referenced[static_cast<std::size_t>(s.b)] = 1;
            }
            for (const ContactPair& cp : pairs) {
                referenced[static_cast<std::size_t>(cp.a)] = 1;
                referenced[static_cast<std::size_t>(cp.b)] = 1;
            }
            for (int i = 0; i < n_nodes; ++i) {
                if (referenced[static_cast<std::size_t>(i)]) continue;
                double load2 = 0.0;
                for (int k = 0; k < 3; ++k) {
                    const double f = nodal_forces[static_cast<std::size_t>(i) * 3 + k];
                    load2 += f * f;
                }
                if (load2 > 0.0) {
                    res.error =
                        "fea_static: node " + std::to_string(i) +
                        " carries an applied load but belongs to no element, bond tie or "
                        "contact pair — the force would act on nothing. Re-resolve the "
                        "load onto the meshed body (a node left behind by mesh repair is "
                        "not part of the domain).";
                    return res;
                }
                for (int k = 0; k < 3; ++k) fixed[static_cast<std::size_t>(i) * 3 + k] = 1;
                ++res.unreferenced_nodes_pinned;
            }
        }
        reduced.assign(n_dof, -1);
        n_free = 0;
        for (int d = 0; d < n_dof; ++d)
            if (!fixed[d]) reduced[d] = n_free++;
        if (n_free == 0) {
            res.error = "fea_static: all DOFs constrained";
            return res;
        }
        if (res.unreferenced_nodes_pinned > 0)
            prof.note("%d node(s) reference no element and were eliminated (zero rows)",
                      res.unreferenced_nodes_pinned);

        prof.mark("setup+dof-map");
        // Assemble the reduced free-free stiffness DIRECTLY into a fixed sparsity
        // pattern (see BlockPattern): no triplet list, so the assembly costs 12 bytes
        // per stored nonzero once instead of 16 bytes per element-DOF PAIR. The
        // pattern carries the element cliques plus every bond tie and every contact
        // CANDIDATE, which makes it invariant across the contact active-set loop.
        std::vector<std::array<int, 2>> extra_pairs;
        extra_pairs.reserve(bond_springs.size() + pairs.size());
        for (const FeaBolt& bolt : bolts) {
            const BoltRows& b = bolt.in_matrix();
            for (std::size_t i = 0; i < b.nodes.size(); ++i)
                for (std::size_t j = i + 1; j < b.nodes.size(); ++j)
                    if (b.nodes[i] != b.nodes[j]) extra_pairs.push_back({b.nodes[i], b.nodes[j]});
        }
        for (const BondSpring& s : bond_springs) {
            if (s.a < 0 || s.a >= n_nodes || s.b < 0 || s.b >= n_nodes || s.a == s.b) continue;
            extra_pairs.push_back({s.a, s.b});
        }
        for (const ContactSpring& s : contact_springs) append_couplings(s, extra_pairs);

        BlockPattern bp;
        try {
            bp = build_block_pattern(n_nodes, tets, stride, reduced, extra_pairs, cancel_token);
        } catch (const std::bad_alloc&) {
            throw;
        } catch (const std::exception& e) {
            res.error = e.what();
            return res;
        }
        if (iterative) {
            auto& report = res.iterative;
            report.free_dofs = static_cast<uint64_t>(n_free);
            report.stored_nonzeros = 9ull * bp.col.size();
            const long double nnz = report.stored_nonzeros, n = n_free;
            // The phase model and margin are iccg_storage's; contact adds its base
            // values and candidate pairs, which live for the whole active-set loop.
            const IccgStorage storage =
                (tet10 ? two_level_storage : iccg_storage)(nnz, n, n_nodes, static_cast<long double>(n_tets));
            const long double contact = contact_mode
                ? nnz * sizeof(double) + static_cast<long double>(pairs.size()) *
                  (2 * sizeof(ContactPair) + 16 * sizeof(double)) : 0;
            if (!admit_iccg(kIccgMargin * (storage.matrix + storage.solve) + contact +
                                (40ull << 20),
                            "ICCG matrix/preconditioner/recovery (storage bound)", res))
                return res;
        }
        if (cancelled()) return cancel_result();
        prof.note("nodes=%d  n_dof=%d  n_elems=%d  nodes/elem=%d  free_dof=%d", n_nodes, n_dof,
                  n_tets, nodes_per_elem, n_free);
        prof.note("pattern: %d free nodes, %d blocks, nnz=%lld (~%.1f MB, %.0f B/elem)",
                  bp.n_free_nodes, bp.blocks(), 9LL * bp.blocks(),
                  static_cast<double>(9LL * bp.blocks()) * (sizeof(double) + sizeof(int)) /
                      1.048576e6,
                  n_tets > 0 ? static_cast<double>(9LL * bp.blocks()) *
                                   (sizeof(double) + sizeof(int)) / n_tets
                             : 0.0);
        Eigen::SparseMatrix<double> Kff;
        {
            std::string perr;
            if (!make_pattern_matrix(bp, Kff, perr)) {
                res.error = perr;
                return res;
            }
        }
        prof.mark("build-sparsity-pattern");
        if (Kff.nonZeros() == 0) {
            res.error = "fea_static: no valid elements contributed stiffness";
            return res;
        }
        double* kval = Kff.valuePtr();
        const int asm_threads = fea_assembly_threads(n_tets);
        bool asm_ok = true;
        if (hex8) {
            // ── hex8 path (8-node trilinear, 2x2x2 Gauss) ────────────────────────
            const HexGauss8 hg;
            asm_ok = assemble_chunked<8>(n_tets, tets, bp, kval,
                                         [&](int e, Eigen::Matrix<double, 24, 24>& Ke) {
                const auto& C = element_material(e).C;
                std::array<Eigen::Vector3d, 8> ep;
                for (int j = 0; j < 8; ++j) ep[j] = node_pt(tets[e * 8 + j]);
                Ke.setZero();
                for (int g = 0; g < 8; ++g) {
                    Eigen::Matrix<double, 6, 24> B;
                    double detJ;
                    if (!hex8_B_at(ep, hg.pt[g][0], hg.pt[g][1], hg.pt[g][2], B, detJ))
                        return false;
                    Ke += B.transpose() * C * B * (std::abs(detJ) * hg.w[g]);
                }
                return true;
            }, cancel_token, asm_threads);
        } else if (!tet10) {
            // ── tet4 path (element math UNCHANGED) ───────────────────────────────
            asm_ok = assemble_chunked<4>(n_tets, tets, bp, kval,
                                         [&](int e, Eigen::Matrix<double, 12, 12>& Ke) {
                const auto& C = element_material(e).C;
                std::array<Eigen::Vector3d, 4> ep;
                for (int j = 0; j < 4; ++j) ep[j] = node_pt(tets[e * 4 + j]);
                Eigen::Matrix<double, 6, 12> B;
                double vol;
                if (!tet4_B(ep, B, vol)) return false;
                Ke = B.transpose() * C * B * vol;
                return true;
            }, cancel_token, asm_threads);
        } else {
            // ── tet10 path (quadratic isoparametric, 4-point Gauss) ──────────────
            asm_ok = assemble_chunked<10>(n_tets, tets, bp, kval,
                                          [&](int e, Eigen::Matrix<double, 30, 30>& Ke) {
                const auto& C = element_material(e).C;
                std::array<Eigen::Vector3d, 10> ep;
                for (int j = 0; j < 10; ++j) ep[j] = node_pt(tets[e * 10 + j]);
                Ke.setZero();
                for (int g = 0; g < 4; ++g) {
                    Eigen::Matrix<double, 6, 30> B;
                    double detJ;
                    Eigen::Matrix<double, 10, 3> dNxyz;
                    if (!tet10_B_at(ep, gauss.pt[g][0], gauss.pt[g][1], gauss.pt[g][2], B,
                                    detJ, dNxyz))
                        return false;
                    Ke += B.transpose() * C * B * (std::abs(detJ) * gauss.w[g]);
                }
                return true;
            }, cancel_token, asm_threads);
        }
        if (cancelled()) return cancel_result();
        if (!asm_ok) {
            res.error = "fea_static: element assembly failed on a degenerate element";
            return res;
        }
        prof.mark("assemble-elements");
        // Bonded ties: penalty-spring stiffness scattered AFTER element assembly. A tie into a fixed node grounds the free side, which is
        // the correct penalty behaviour. Default-empty, so single-part solves are
        // untouched.
        if (!bond_springs.empty()) {
            std::size_t n_applied = 0;
            for (const BondSpring& s : bond_springs) {
                if (s.a < 0 || s.a >= n_nodes || s.b < 0 || s.b >= n_nodes || s.a == s.b) continue;
                s.stiffness([&](int row, int i, int column, int j, double k) {
                    add_entry(bp, kval, row, column, i, j, k);
                });
                ++n_applied;
            }
            prof.note("bond springs: %zu applied (of %zu requested)", n_applied,
                      bond_springs.size());
        }
        const bool bolts_ahead = contact_mode && !iterative && !frictional &&
                                 requested_solver_kind() == fea_factor_cache_detail::default_solver_kind() &&
                                 std::any_of(bolts.begin(), bolts.end(), [](const FeaBolt& b) { return b.k_axial_next > 0.0; });
        for (const FeaBolt& bolt : bolts) {
            const BoltRows& b = bolt.in_matrix();
            for (std::size_t row = 0; row < b.rows.size(); ++row) {
                const double k = bolt.stiffness(row) + (bolts_ahead && row == 0 ? bolt.k_axial_next : 0.0);
                if (k == 0.0) continue;
                const auto& c = b.rows[row];
                for (std::size_t i = 0; i < b.nodes.size(); ++i)
                    for (std::size_t j = 0; j < b.nodes.size(); ++j)
                        for (int di = 0; di < 3; ++di)
                            for (int dj = 0; dj < 3; ++dj)
                                add_entry(bp, kval, b.nodes[i], b.nodes[j], di, dj,
                                          k * c[i][static_cast<std::size_t>(di)] *
                                              c[j][static_cast<std::size_t>(dj)]);
            }
        }
        // The matrix has the springs of the bolts between a sample of their nodes, and perhaps those of the next solve. This
        // takes them out and puts in the whole ones.
        LowRank whole_bolts;
        if (std::any_of(bolts.begin(), bolts.end(), [](const FeaBolt& b) { return !b.few.nodes.empty(); })) {
            std::vector<Eigen::Triplet<double>> entries;
            std::vector<double> k;
            const auto add = [&](const BoltRows& b, std::size_t row, double stiffness) {
                if (stiffness == 0.0) return;
                for (std::size_t i = 0; i < b.nodes.size(); ++i)
                    for (std::size_t c = 0; c < 3; ++c)
                        if (const std::size_t d = static_cast<std::size_t>(b.nodes[i]) * 3 + c; reduced[d] >= 0 && !roller[d])
                            entries.emplace_back(reduced[d], static_cast<int>(k.size()), b.rows[row][i][c]);
                k.push_back(stiffness);
            };
            for (const FeaBolt& bolt : bolts) {
                if (bolts_ahead) add(bolt.in_matrix(), 0, -bolt.k_axial_next);
                for (std::size_t row = 0; row < bolt.rows.size() && !bolt.few.nodes.empty(); ++row) {
                    add(bolt, row, bolt.stiffness(row));
                    add(bolt.few, row, -bolt.stiffness(row));
                }
            }
            whole_bolts.rows.resize(n_free, static_cast<Eigen::Index>(k.size()));
            whole_bolts.rows.setFromTriplets(entries.begin(), entries.end());
            whole_bolts.k = Eigen::Map<const Eigen::VectorXd>(k.data(), static_cast<Eigen::Index>(k.size()));
        }
        const auto hold_rollers = [&] {
            if (roller_dofs.empty()) return;
            std::vector<char> held(static_cast<std::size_t>(n_free), 0);
            for (int d = 0; d < n_dof; ++d)
                if (roller[d] && reduced[d] >= 0) held[static_cast<std::size_t>(reduced[d])] = 1;
            double diag_sum = 0.0;
            int diag_n = 0;
            for (int c = 0; c < Kff.outerSize(); ++c)
                for (Eigen::SparseMatrix<double>::InnerIterator it(Kff, c); it; ++it)
                    if (it.row() == it.col()) { diag_sum += std::abs(it.value()); ++diag_n; }
            const double diag = diag_n > 0 && diag_sum > 0.0 ? diag_sum / diag_n : 1.0;
            for (int c = 0; c < Kff.outerSize(); ++c)
                for (Eigen::SparseMatrix<double>::InnerIterator it(Kff, c); it; ++it)
                    if (held[static_cast<std::size_t>(it.row())] ||
                        held[static_cast<std::size_t>(it.col())])
                        it.valueRef() = it.row() == it.col() ? diag : 0.0;
        };
        hold_rollers();
        prof.note("Kff %dx%d  nnz=%lld  (~%.1f MB compressed)", n_free, n_free,
                  static_cast<long long>(Kff.nonZeros()),
                  static_cast<double>(Kff.nonZeros()) * (sizeof(double) + sizeof(int)) / 1.048576e6);
        prof.mark("build-sparse-matrix");

        Eigen::VectorXd ff(n_free);
        for (int d = 0; d < n_dof; ++d)
            if (reduced[d] >= 0) ff(reduced[d]) = roller[d] ? 0.0 : nodal_forces[d];
        if (!(ff.squaredNorm() > 0.0)) {
            res.error = "fea_static: no non-zero force acts on a free DOF";
            return res;
        }
        if (cancelled()) return cancel_result();

        // Only ONE heavy factorization runs per process at a time (see SolveGateLock):
        // beyond this point the solve holds the host's solve slot, and how long it
        // waited for it is reported so a queued run is not read as a slow one.
        SolveGateLock gate(n_free);
        res.solve_wait_ms = gate.waited_ms();
        if (gate.waited_ms() > 0.0)
            prof.note("solve gate: waited %.0f ms behind another heavy solve",
                      gate.waited_ms());
        // The reduced stiffness (Dirichlet rows eliminated during assembly) is
        // symmetric positive definite for every element order, so the factorization
        // ladder is Cholesky-first — supernodal LLT, then SimplicialLDLT(AMD) — with
        // SparseLU only for a non-positive pivot. See factor_and_solve / SolverKind.
        //
        // ── Contact topology, shared by the elastic and the plastic loop ─────
        // Which nodes reach a fixture through ELEMENTS and bond ties never changes, so
        // the skeleton is built once and an iteration of either loop adds only its own
        // active pairs. The plastic path needs exactly the same seed and the same
        // mechanism gate — a part held only by contact is a mechanism whether or not
        // the material under the seat yields — so neither is written twice.
        const int n_pairs = static_cast<int>(pairs.size());
        contact_active.assign(static_cast<std::size_t>(n_pairs), 0);
        std::vector<int> base_parent(static_cast<std::size_t>(n_nodes));
        for (int i = 0; i < n_nodes; ++i) base_parent[static_cast<std::size_t>(i)] = i;
        auto uf_find = [](std::vector<int>& p, int x) {
            while (p[static_cast<std::size_t>(x)] != x) {
                p[static_cast<std::size_t>(x)] =
                    p[static_cast<std::size_t>(p[static_cast<std::size_t>(x)])];
                x = p[static_cast<std::size_t>(x)];
            }
            return x;
        };
        auto uf_unite = [&](std::vector<int>& p, int a, int b) {
            a = uf_find(p, a);
            b = uf_find(p, b);
            if (a != b) p[static_cast<std::size_t>(std::max(a, b))] = std::min(a, b);
        };
        std::vector<char> meshed(static_cast<std::size_t>(n_nodes), 0);
        for (int e = 0; e < n_tets; ++e) {
            const int* tn = &tets[static_cast<std::size_t>(e) * stride];
            for (int j = 0; j < stride; ++j) meshed[static_cast<std::size_t>(tn[j])] = 1;
            for (int j = 1; j < stride; ++j) uf_unite(base_parent, tn[0], tn[j]);
        }
        for (const BondSpring& s : bond_springs) uf_unite(base_parent, s.a, s.b);
        // The equation of a held direction says that nothing moves there. Touching points may
        // not add to it.
        const auto add_touching = [&](int row, int col, int i, int j, double v) {
            if (!roller[static_cast<std::size_t>(row) * 3 + i] && !roller[static_cast<std::size_t>(col) * 3 + j])
                add_entry(bp, kval, row, col, i, j, v);
        };
        // A bolt still being tightened holds nothing by itself: only the contact it closes does.
        for (const FeaBolt& b : bolts)
            if (b.k_axial > 0.0)
                for (int nid : b.nodes) uf_unite(base_parent, b.nodes.front(), nid);
        // What the directions held by rollers and symmetry planes stop a body from doing when it moves
        // as one piece: three shifts and three turns about the middle of the model.
        using Rigid = Eigen::Matrix<double, 6, 6>;
        using RigidRow = Eigen::Matrix<double, 6, 1>;
        std::map<int, Rigid> roller_hold;
        const auto roller_row = [](int d, const Eigen::Vector3d& arm) {
            Eigen::Matrix<double, 6, 1> row = Eigen::Matrix<double, 6, 1>::Zero();
            row(d % 3) = 1.0;
            row.tail<3>() = arm.cross(Eigen::Vector3d::Unit(d % 3));
            return row;
        };
        if (contact_mode && !roller_dofs.empty()) {
            Eigen::Vector3d low = node_pt(tets.front()), high = low;
            for (int nid : tets) {
                low = low.cwiseMin(node_pt(nid));
                high = high.cwiseMax(node_pt(nid));
            }
            for (int d : roller_dofs) {
                const auto row = roller_row(d, (node_pt(d / 3) - 0.5 * (low + high)) / (high - low).norm());
                roller_hold.try_emplace(uf_find(base_parent, d / 3), Rigid::Zero()).first->second +=
                    row * row.transpose();
            }
        }
        // The bodies that supports hold, where `parent` joins those that move together. A roller
        // holds a body only together with others that stop every shift and turn.
        const auto anchored_roots = [&](std::vector<int>& parent) {
            std::set<int> anchored;
            for (int nid : fixed_nodes) anchored.insert(uf_find(parent, nid));
            std::map<int, Rigid> together;
            for (const auto& [root, hold] : roller_hold)
                together.try_emplace(uf_find(parent, root), Rigid::Zero()).first->second += hold;
            for (const auto& [root, hold] : together)
                if (Eigen::SelfAdjointEigenSolver<Rigid>(hold, Eigen::EigenvaluesOnly).eigenvalues()(0) >
                    1e-10 * hold.trace())
                    anchored.insert(root);
            return anchored;
        };
        // A clearance body's first iterate must travel WITH its load, not be
        // pulled towards every side of an enclosing bore at once. Sum loads over
        // element+bond components so a pressed sleeve and its plate are one support.
        std::set<int> fixed_roots;
        if (contact_mode) fixed_roots = anchored_roots(base_parent);
        std::map<int, Eigen::Vector3d> component_force;
        if (contact_mode)
            for (int i = 0; i < n_nodes; ++i) {
                if (!meshed[static_cast<std::size_t>(i)]) continue;
                const int root = uf_find(base_parent, i);
                if (fixed_roots.count(root)) continue;
                auto it = component_force.try_emplace(root, Eigen::Vector3d::Zero()).first;
                for (int c = 0; c < 3; ++c)
                    it->second[c] += nodal_forces[static_cast<std::size_t>(i) * 3 + c];
            }
        for (const auto& [root, hold] : roller_hold)
            if (const auto it = component_force.find(root); it != component_force.end())
                for (int c = 0; c < 3; ++c)
                    if (hold(c, c) > 0.0) it->second[c] = 0.0;  // the roller takes it
        std::vector<char> load_closing(static_cast<std::size_t>(n_pairs), 0);
        std::vector<char> load_directed(static_cast<std::size_t>(n_pairs), 0);
        for (int p = 0; p < n_pairs; ++p) {
            const auto& cp = pairs[static_cast<std::size_t>(p)];
            Eigen::Vector3d relative_force = Eigen::Vector3d::Zero();
            const auto a = component_force.find(uf_find(base_parent, cp.a));
            const auto b = component_force.find(uf_find(base_parent, cp.b));
            if (a != component_force.end()) relative_force += a->second;
            if (b != component_force.end()) relative_force -= b->second;
            const double magnitude = relative_force.norm();
            load_directed[static_cast<std::size_t>(p)] = magnitude > 1e-12;
            load_closing[static_cast<std::size_t>(p)] =
                relative_force.dot(Eigen::Vector3d(cp.n[0], cp.n[1], cp.n[2])) >
                1e-10 * std::max(magnitude, 1e-12);
        }
        // Before dropping a load-bearing component's last support, retain its
        // load-facing travel pairs for the next iterate. They are NOT converged
        // contacts until the solved gap/force complementarity test accepts them.
        // Opposite-facing pairs cannot rescue a genuine lift-off.
        auto preserve_load_support = [&](std::vector<char>& next) {
            std::vector<int> parent = base_parent;
            for (int p = 0; p < n_pairs; ++p)
                if (next[static_cast<std::size_t>(p)])
                    uf_unite(parent, pairs[static_cast<std::size_t>(p)].a,
                             pairs[static_cast<std::size_t>(p)].b);
            const std::set<int> anchored = anchored_roots(parent);
            bool retained = false;
            for (int p = 0; p < n_pairs; ++p) {
                const auto at = static_cast<std::size_t>(p);
                if (next[at] || !contact_active[at] || !load_closing[at]) continue;
                const auto& cp = pairs[at];
                if (anchored.count(uf_find(parent, cp.a)) &&
                    anchored.count(uf_find(parent, cp.b))) continue;
                next[at] = 1;
                retained = true;
            }
            return retained;
        };
        auto seed_anchors_all = [&]() {
            std::vector<int> parent = base_parent;
            for (int p = 0; p < n_pairs; ++p)
                if (contact_active[static_cast<std::size_t>(p)])
                    uf_unite(parent, pairs[static_cast<std::size_t>(p)].a,
                             pairs[static_cast<std::size_t>(p)].b);
            const std::set<int> anchored = anchored_roots(parent);
            for (int i = 0; i < n_nodes; ++i) {
                if (!meshed[static_cast<std::size_t>(i)]) continue;
                if (!anchored.count(uf_find(parent, i))) return false;
            }
            return true;
        };
        auto seed_within = [&](double tol) {
            int n = 0;
            for (int p = 0; p < n_pairs; ++p) {
                const char on = pairs[static_cast<std::size_t>(p)].gap0 <= tol ? 1 : 0;
                contact_active[static_cast<std::size_t>(p)] = on;
                n += on;
            }
            return n;
        };
        // Mechanism gate on the CURRENT active set: a part whose contact has fully
        // separated is free to fly off and its "solution" is arbitrary. Empty return
        // = every meshed component still reaches a fixture.
        auto contact_mechanism_error = [&](int iter) -> std::string {
            std::vector<int> parent = base_parent;
            for (int p = 0; p < n_pairs; ++p)
                if (contact_active[static_cast<std::size_t>(p)])
                    uf_unite(parent, pairs[static_cast<std::size_t>(p)].a,
                             pairs[static_cast<std::size_t>(p)].b);
            const std::set<int> anchored = anchored_roots(parent);
            std::set<int> floating;
            for (int i = 0; i < n_nodes; ++i) {
                if (!meshed[static_cast<std::size_t>(i)]) continue;
                const int root = uf_find(parent, i);
                if (!anchored.count(root)) floating.insert(root);
            }
            if (floating.empty()) return std::string();
            int still_active = 0;
            for (char c : contact_active) still_active += c ? 1 : 0;
            return "fea_static: contact separated — " + std::to_string(floating.size()) +
                   " mesh component(s) reach no fixture with " +
                   std::to_string(still_active) + " of " + std::to_string(n_pairs) +
                   " candidate contact pair(s) still active (iteration " +
                   std::to_string(iter) +
                   "). The load pulls the parts APART, so nothing holds them: a "
                   "unilateral contact carries compression only. Reverse the load "
                   "into the joint, or fixture the lifting part.";
        };
        if (contact_mode) {
            // ── Where the active set STARTS ───────────────────────────────────
            // An active pair whose gap0 > 0 carries k·gap0 of TENSION on this
            // iteration's right-hand side: that is how a part held only by contact
            // travels into its seat, and it is also how a wide candidate set wrecks
            // the loop. Starting EVERY candidate active put all 11989 pairs of the
            // live keyway interface (gaps 0 … 0.4 mm) in tension at once, so the
            // first iterate was thousands of open pairs being dragged shut rather
            // than the 1500 N load pressing a seated arc, and which pairs survived
            // the closure test afterwards was round-off luck: 8, then 12, then 13,
            // then 2 pairs across otherwise identical runs of the same request.
            //
            // So the ladder, in order, taking the first rung that anchors every
            // meshed component through contact (an unanchored component is the
            // mechanism refusal below, and a rung that seats too few pairs to
            // constrain a body's rotations is one the ladder should step past):
            //
            //   1. CLOSED pairs only, gap0 <= 0. Exactly the closure test the loop
            //      itself applies (step 3), so the seed is the state the loop would
            //      compute for a body already seated, and — because
            //      fea_contact_candidates clamps initial penetration to 0 — it
            //      carries no preload at all.
            //   2. SEATABLE pairs, gap0 <= seat_tolerance_mm: the gaps the mesh
            //      cannot tell from touching (fea_contact.h kSeatFractionH). This is
            //      the rung for an interface that has to CLOSE — two flat faces
            //      across a uniform air gap, a concentric pin in a clearance bore —
            //      where the k·gap0 pull is the physics, not an artefact.
            //   3. Every candidate: the caller supplied no seat tolerance, or the
            //      seatable set still leaves a part floating, so there is nothing to
            //      lose by handing the widest set to the loop.
            //
            // Mirrors fea_contact.h's kContactMinActivePairs, which is the bar the
            // study itself is judged on. Not included from there: this file is the
            // pure kernel and fea_contact.h is built on top of it.
            constexpr int kContactSeedMinPairs = 6;
            const double seat_tol = contact_options.seat_tolerance_mm;
            const char* seed_rung = "closed (gap0 <= 0)";
            int n_seeded = seed_within(0.0);
            // A seed too small to constrain a body's rotations is a mechanism the
            // topological check above cannot see, so below that bar the ladder steps
            // on to the seatable set.
            if ((n_seeded < kContactSeedMinPairs || !seed_anchors_all()) &&
                seat_tol > 0.0) {
                const int n_seatable = seed_within(seat_tol);
                if (n_seatable > n_seeded) {
                    n_seeded = n_seatable;
                    seed_rung = "seatable (gap0 <= seat tolerance)";
                } else {
                    n_seeded = seed_within(0.0);
                }
            }
            if (!seed_anchors_all()) {
                contact_active.assign(static_cast<std::size_t>(n_pairs), 1);
                n_seeded = n_pairs;
                seed_rung = "every candidate";
            }
            if (const std::vector<char>& before = contact_options.touching_start; !frictional && before.size() == pairs.size()) {
                const std::vector<char> seed = std::exchange(contact_active, before);
                if (seed_anchors_all()) {
                    n_seeded = static_cast<int>(std::count(before.begin(), before.end(), char{1}));
                    seed_rung = "those that touched before";
                } else {
                    contact_active = seed;
                }
            }
            prof.note("contact seed: %d of %d pair(s) start active — %s", n_seeded,
                      n_pairs, seed_rung);

            // Statics first: a part that only contact holds tips when no set of pushes balances
            // its load, however the solve ends. Parts that lean on each other are judged
            // together. A study may leave up to 10 % of its load sideways, so the pushes lean as
            // far as the forces alone need. Any further lean would hold a moment like friction.
            std::vector<int> group_parent = base_parent;
            const std::set<int>& held = fixed_roots;
            int alone = -1;  // when set, the one part that may move
            const auto is_free = [&](int node) {
                const int root = uf_find(base_parent, node);
                return !held.count(root) && (alone < 0 || root == alone);
            };
            for (const ContactPair& cp : pairs)
                if (is_free(cp.a) && is_free(cp.b)) uf_unite(group_parent, cp.a, cp.b);
            std::map<int, std::vector<const ContactPair*>> groups;
            if (bolts.empty())
                for (const ContactPair& cp : pairs)
                    if (is_free(cp.a) || is_free(cp.b))
                        groups[uf_find(group_parent, is_free(cp.a) ? cp.a : cp.b)].push_back(&cp);
            // Fills res.error when the statics refuse the parts in `touching` that may move.
            const auto check_statics = [&](int group, const std::vector<const ContactPair*>& touching) {
                struct Part { int row; Eigen::Vector3d low, high; };
                std::map<int, Part> parts;
                for (const ContactPair* cp : touching)
                    for (const auto& [node, weight] : cp->opening) {
                        if (!is_free(node)) continue;
                        const Eigen::Vector3d x = node_pt(node);
                        const auto it = parts.try_emplace(uf_find(base_parent, node),
                            Part{static_cast<int>(parts.size()) * 6, x, x}).first;
                        it->second.low = it->second.low.cwiseMin(x);
                        it->second.high = it->second.high.cwiseMax(x);
                    }
                const Eigen::Index rows = static_cast<Eigen::Index>(parts.size()) * 6;
                // A roller pushes and pulls, so what its directions can balance is no question. They
                // are taken out of the load and out of every push.
                std::map<int, Rigid> unheld;  // by first row
                for (int d : roller_dofs)
                    if (const auto it = parts.find(uf_find(base_parent, d / 3)); it != parts.end()) {
                        const Part& part = it->second;
                        const auto row = roller_row(d, (node_pt(d / 3) - 0.5 * (part.low + part.high)) /
                                                           std::max(0.5 * (part.high - part.low).norm(), 1e-9));
                        unheld.try_emplace(part.row, Rigid::Zero()).first->second += row * row.transpose();
                    }
                for (auto& [row, hold] : unheld) {
                    const Eigen::SelfAdjointEigenSolver<Rigid> ways(hold);
                    hold.setIdentity();
                    for (int i = 0; i < 6; ++i)
                        if (ways.eigenvalues()(i) > 1e-8 * ways.eigenvalues()(5))
                            hold -= ways.eigenvectors().col(i) * ways.eigenvectors().col(i).transpose();
                }
                const auto leave_out_held = [&](auto&& to) {
                    for (const auto& [row, free] : unheld)
                        to.template segment<6>(row) = (free * to.template segment<6>(row)).eval();
                };
                // Friction leans a push by up to its coefficient, any way round. The ways
                // tried lie just outside that cone, so a load it could hold is never refused.
                const int ways_round = frictional ? 32 : 4;
                const Eigen::Index cols = static_cast<Eigen::Index>(touching.size()) * ways_round;
                if (rows * cols > 50000000) {
                    if (contact_report) contact_report->tipping_unchecked = true;
                    return;
                }
                // Force and moment about the middle of the seat, in units of its half size.
                const auto add_force = [&](auto&& to, int node, const Eigen::Vector3d& at,
                                           const Eigen::Vector3d& f) {
                    const auto it = parts.find(uf_find(base_parent, node));
                    if (it == parts.end()) return;
                    const Part& part = it->second;
                    const double size = std::max(0.5 * (part.high - part.low).norm(), 1e-9);
                    to.template segment<3>(part.row) += f;
                    to.template segment<3>(part.row + 3) +=
                        (at - 0.5 * (part.low + part.high)).cross(f) / size;
                };
                // The last row holds the pushes to about 100 times the load: without a limit, a
                // tiny error in their lines could balance any moment by squeezing harder.
                Eigen::VectorXd load = Eigen::VectorXd::Zero(rows + 1);
                double total = 0.0;
                for (int i = 0; i < n_nodes; ++i) {
                    const Eigen::Vector3d f(nodal_forces[i * 3ull], nodal_forces[i * 3ull + 1],
                                            nodal_forces[i * 3ull + 2]);
                    if (f.isZero(0.0) || !parts.count(uf_find(base_parent, i))) continue;
                    add_force(load, i, node_pt(i), -f);
                    total += f.norm();
                }
                if (!(total > 0.0)) return;
                load /= total;
                leave_out_held(load);
                if (!(load.norm() > 1e-6)) return;
                double tipping = 0.0;
                bool squeezed = false, settled = true;
                const std::vector<double> leans =
                    frictional ? std::vector<double>{1.0 / std::cos(M_PI / ways_round)}
                               : std::vector<double>{0.0, 0.01, 0.02, 0.05, 0.1};
                for (const double lean : leans) {
                    Eigen::MatrixXd push = Eigen::MatrixXd::Zero(rows + 1, cols);
                    for (Eigen::Index p = 0; p < static_cast<Eigen::Index>(touching.size()); ++p) {
                        const ContactPair& cp = *touching[static_cast<std::size_t>(p)];
                        const Eigen::Vector3d& n = cp.support;
                        if (n.isZero(0.0)) continue;
                        const Eigen::Vector3d side = lean * n.unitOrthogonal(), other = n.cross(side);
                        const Eigen::Vector3d ways[4] = {n + side, n - side, n + other, n - other};
                        const int n_ways = frictional ? (cp.mu > 0.0 ? ways_round : 1) : (lean > 0.0 ? 4 : 1);
                        for (int w = 0; w < n_ways; ++w) {
                            Eigen::Vector3d way = frictional ? n : ways[w];
                            if (frictional) {
                                const double turn = 2.0 * M_PI * w / ways_round;
                                way += cp.mu * (std::cos(turn) * side + std::sin(turn) * other);
                            }
                            const Eigen::Index at = p * ways_round + w;
                            add_force(push.col(at), cp.a, cp.at, -way);
                            add_force(push.col(at), cp.b, cp.at, way);
                            leave_out_held(push.col(at));
                            push(rows, at) = 1e-4 / load.norm();
                            const double length = push.col(at).norm();
                            if (length > 0.0) push.col(at) /= length;
                        }
                    }
                    Eigen::MatrixXd forces(rows / 2, cols);
                    Eigen::VectorXd force_load(rows / 2);
                    for (Eigen::Index r = 0; r < rows / 6; ++r) {
                        forces.middleRows<3>(r * 3) = push.middleRows<3>(r * 6);
                        force_load.segment<3>(r * 3) = load.segment<3>(r * 6);
                    }
                    // A load that pulls the parts apart has its own refusal below.
                    if (force_load.norm() > 1e-9 && unbalanced_by_pushes(forces, force_load, settled) > 0.01) {
                        if (frictional) res.error = kSlidesAway;
                        continue;
                    }
                    tipping = unbalanced_by_pushes(push.topRows(rows), load.head(rows), settled);
                    squeezed = tipping <= 0.01 &&
                        std::hypot(tipping, 0.01) < unbalanced_by_pushes(push, load, settled);
                    prof.note("contact statics: %.4g of the load is left on the parts at node %d "
                              "with a lean of %g", tipping, group, lean);
                    break;
                }
                if (!settled && contact_report) contact_report->tipping_unchecked = true;
                if (tipping <= 0.01 && !squeezed) return;
                res.error = squeezed ? kSqueezesTooHard : frictional ? kSlidesAway : kTipsOver;
            };
            for (const auto& [group, touching] : groups) {
                check_statics(group, touching);
                if (res.error.empty()) continue;
                // Which part is it? One that its neighbours could not hold even if they stood
                // still. Without such a part they go together.
                if (frictional && contact_report) {
                    const std::string why = res.error;
                    std::set<int> roots;
                    for (const ContactPair* cp : touching)
                        for (int node : {cp->a, cp->b})
                            if (is_free(node)) roots.insert(uf_find(base_parent, node));
                    for (int root : roots) {
                        alone = root;
                        std::vector<const ContactPair*> own;
                        for (const ContactPair* cp : touching)
                            if (is_free(cp->a) || is_free(cp->b)) own.push_back(cp);
                        res.error.clear();
                        check_statics(root, own);
                        if (!res.error.empty()) contact_report->loose_parts.push_back(root);
                    }
                    alone = -1;
                    if (contact_report->loose_parts.empty())
                        contact_report->loose_parts.assign(roots.begin(), roots.end());
                    res.error = why;
                }
                return res;
            }
        }

        if (plastic_mode) {
            // ── Elastic-plastic: incremental Newton-Raphson load stepping ─────
            //
            // The load is applied in fractions lambda of the requested load, and each
            // increment is solved by Newton-Raphson on
            //
            //     r(u) = lambda * F_ext - f_int(u, state_n) = 0
            //
            // where f_int integrates the RETURN-MAPPED stress over every element and
            // the tangent is assembled from the CONSISTENT tangent at every Gauss
            // point. The material state advances only when an increment CONVERGES —
            // every radial return measures from the committed state_n, never from a
            // mid-Newton guess — which is what makes the path history a property of
            // the load schedule instead of the iteration count.
            //
            // Contact is resolved INSIDE the increment: the active set is settled at
            // this load level before the state is committed, so a yielding edge and
            // the patch it is growing see each other within the increment rather than
            // one lagging the other by a whole load step. That ordering IS the
            // redistribution the elastic solve cannot produce.
            const int edof = nodes_per_elem * 3;
            const std::size_t n_gp_total =
                static_cast<std::size_t>(n_tets) * static_cast<std::size_t>(plastic_ngp);
            eps_p.assign(n_gp_total * 6, 0.0);
            eq_plastic.assign(n_gp_total, 0.0);
            gp_volume.assign(n_gp_total, 0.0);
            // Element geometry is fixed (small strain — the mesh is never updated), so
            // the quadrature weights are computed once and double as the integration
            // measure the plastic volume is summed over.
            {
                std::array<Eigen::Vector3d, 10> ep;
                Eigen::Matrix<double, 6, 30> B;
                for (int e = 0; e < n_tets; ++e) {
                    const int* tn = &tets[static_cast<std::size_t>(e) * stride];
                    for (int j = 0; j < stride; ++j)
                        ep[static_cast<std::size_t>(j)] = node_pt(tn[j]);
                    for (int g = 0; g < plastic_ngp; ++g) {
                        double w = 0.0;
                        if (!fea_element_gauss_b(nodes_per_elem, ep.data(), g, B, w)) {
                            res.error = "fea_static: degenerate element " +
                                        std::to_string(e) + " at Gauss point " +
                                        std::to_string(g);
                            return res;
                        }
                        gp_volume[static_cast<std::size_t>(e) * plastic_ngp + g] = w;
                    }
                }
            }
            bool stays_elastic = false;  // only while the elastic predictor below runs
            const std::size_t knnz = static_cast<std::size_t>(Kff.nonZeros());
            auto solver = make_solver(requested_solver_kind());
            const bool symbolic_ok = solver->analyze(Kff);
            prof.mark("plastic symbolic analyze");
            std::string solver_label;
            // One tangent solve, down the SAME ladder a linear solve uses. Unlike the
            // elastic stiffness the consistent tangent is NOT positive definite in
            // general — at a limit point it is singular by construction, which is the
            // physics of collapse and not a defect — so a Cholesky refusal here walks
            // the ladder silently instead of raising a conditioning warning.
            // `also` is a second right-hand side for the same tangent.
            auto tangent_solve = [&](const Eigen::VectorXd& rhs, Eigen::VectorXd& out,
                                     const Eigen::VectorXd* also = nullptr,
                                     Eigen::VectorXd* also_out = nullptr) -> bool {
                const int nthreads = fea_solver_threads(n_free);
                apply_solver_thread_cap(nthreads);
                if (symbolic_ok && solver->factorize(Kff)) {
                    out = solver->solve(rhs);
                    if (also) *also_out = solver->solve(*also);
                    if (out.size() == n_free && out.allFinite() && (!also || also_out->allFinite())) {
                        solver_label = solver->label();
                        return true;
                    }
                }
                for (SolverKind k : {SolverKind::Ldlt, SolverKind::Lu}) {
                    auto alt = make_solver(k);
                    if (!alt->analyze(Kff) || !alt->factorize(Kff)) continue;
                    out = alt->solve(rhs);
                    if (also) *also_out = alt->solve(*also);
                    if (out.size() != n_free || !out.allFinite() || (also && !also_out->allFinite())) continue;
                    solver_label = std::string(alt->label()) + " (fallback: " +
                                   solver->label() +
                                   " reported a non-positive pivot — the plastic "
                                   "tangent had softened past positive definite)";
                    return true;
                }
                return false;
            };
            std::vector<double> f_int(static_cast<std::size_t>(n_dof), 0.0);
            std::vector<double> element_force(tets.size() * 3);
            // One pass over the mesh: return-map every Gauss point from the committed
            // state at the current displacement `u`, and then
            //   kTangent  — assemble the consistent tangent into the invariant pattern
            //               AND the internal force (a Newton iteration),
            //   kResidual — the internal force alone, no tangent (a line-search merit
            //               evaluation, which is most of the passes and needs none),
            //   kCommit   — write the new material state back IN PLACE and nothing
            //               else (the pass that ends a converged increment).
            // Reading eps_p_n before writing eps_p is what makes the in-place commit
            // safe (see plastic_radial_return).
            enum AsmMode { kTangent, kResidual, kCommit };
            auto assemble_state = [&](const std::vector<double>& u, AsmMode mode) -> bool {
                const bool commit = (mode == kCommit);
                const bool want_tangent = (mode == kTangent);
                if (!commit) {
                    if (want_tangent) std::memset(kval, 0, knnz * sizeof(double));
                    std::fill(f_int.begin(), f_int.end(), 0.0);
                }
                const auto elements = [&](auto nodes) {
                    enum : int { NPE = decltype(nodes)::value, EDOF = 3 * NPE };
                    const auto element = [&](int e, Eigen::Matrix<double, EDOF, EDOF>* Ke) {
                        const auto& material = element_material(e);
                        const double element_yield = stays_elastic   ? std::numeric_limits<double>::infinity()
                                                     : heterogeneous ? material.yield_mpa
                                                                     : plastic_yield;
                        const int* tn = &tets[static_cast<std::size_t>(e) * NPE];
                        std::array<Eigen::Vector3d, 10> ep;
                        Eigen::Matrix<double, EDOF, 1> ue, fe = Eigen::Matrix<double, EDOF, 1>::Zero();
                        for (int j = 0; j < NPE; ++j) {
                            ep[static_cast<std::size_t>(j)] = node_pt(tn[j]);
                            for (int k = 0; k < 3; ++k)
                                ue(j * 3 + k) = u[static_cast<std::size_t>(tn[j]) * 3 + k];
                        }
                        if (Ke) Ke->setZero();
                        Eigen::Matrix<double, 6, 30> all;
                        Eigen::Matrix<double, 6, 6> D;
                        Eigen::Matrix<double, 6, 1> stress;
                        double ep_scratch[6];
                        for (int g = 0; g < plastic_ngp; ++g) {
                            double w = 0.0;
                            if (!fea_element_gauss_b(NPE, ep.data(), g, all, w)) return false;
                            const Eigen::Matrix<double, 6, EDOF> B = all.template leftCols<EDOF>();
                            const std::size_t gi = static_cast<std::size_t>(e) * plastic_ngp + g;
                            double eq_new = 0.0;
                            plastic_radial_return(material.C, material.mu, element_yield, plastic_hardening,
                                                  B * ue, &eps_p[gi * 6], eq_plastic[gi], stress,
                                                  commit ? &eps_p[gi * 6] : ep_scratch, eq_new, Ke ? &D : nullptr);
                            if (commit) {
                                eq_plastic[gi] = eq_new;
                                continue;
                            }
                            if (Ke) Ke->noalias() += B.transpose() * (D * w * B).eval();
                            fe.noalias() += B.transpose() * (stress * w);
                        }
                        if (!commit)
                            std::copy_n(fe.data(), fe.size(),
                                        element_force.begin() + static_cast<std::ptrdiff_t>(e) * EDOF);
                        return true;
                    };
                    bool good = true;
                    if (want_tangent)
                        good = assemble_chunked<NPE>(n_tets, tets, bp, kval,
                                                     [&](int e, Eigen::Matrix<double, EDOF, EDOF>& Ke) {
                                                         return element(e, &Ke);
                                                     },
                                                     cancel_token, asm_threads);
                    else {
#if defined(CHUDWARE_HAVE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(asm_threads) if (asm_threads > 1) reduction(&& : good)
#endif
                        for (int e = 0; e < n_tets; ++e) good = element(e, nullptr) && good;
                    }
                    if (good && !commit)
                        for (std::size_t i = 0; i < element_force.size(); ++i)
                            f_int[static_cast<std::size_t>(tets[i / 3]) * 3 + i % 3] += element_force[i];
                    return good;
                };
                if (!(hex8    ? elements(std::integral_constant<int, 8>{})
                      : tet10 ? elements(std::integral_constant<int, 10>{})
                              : elements(std::integral_constant<int, 4>{})))
                    return false;
                if (commit) return true;
                // Bond ties and ACTIVE contact pairs are load-carrying members of the
                // same residual: their stiffness goes into the tangent and their
                // internal force into f_int, so the Newton residual is the whole
                // model's out-of-balance rather than the elements' alone.
                for (const BondSpring& s : bond_springs) {
                    if (s.a < 0 || s.a >= n_nodes || s.b < 0 || s.b >= n_nodes ||
                        s.a == s.b)
                        continue;
                    s.stiffness([&](int row, int i, int column, int j, double k) {
                        if (want_tangent) add_entry(bp, kval, row, column, i, j, k);
                        f_int[static_cast<std::size_t>(row) * 3 + static_cast<std::size_t>(i)] +=
                            k * u[static_cast<std::size_t>(column) * 3 + static_cast<std::size_t>(j)];
                    });
                }
                for (int p = 0; p < n_pairs; ++p) {
                    if (!contact_active[static_cast<std::size_t>(p)]) continue;
                    const ContactPair& cp = pairs[static_cast<std::size_t>(p)];
                    const auto du = pair_opening(cp, u);
                    const double rel = along_normal(cp, du);
                    const double gap = cp.gap0 + rel;
                    for (int i = 0; i < 3; ++i) {
                        if (want_tangent)
                            for (int j = 0; j < 3; ++j) {
                                const double kij = (cp.k - cp.kt) * cp.n[i] * cp.n[j] +
                                                   (i == j ? cp.kt : 0.0);
                                if (kij == 0.0) continue;
                                for (const auto& [row, wr] : cp.opening)
                                    for (const auto& [col, wc] : cp.opening)
                                        add_entry(bp, kval, row, col, i, j, wr * wc * kij);
                            }
                        const double force =
                            cp.k * gap * cp.n[i] + cp.kt * (du[i] - rel * cp.n[i]);
                        for (const auto& [node, weight] : cp.opening)
                            f_int[static_cast<std::size_t>(node) * 3 + i] += weight * force;
                    }
                }
                return true;
            };

            // ── The load ladder ──────────────────────────────────────────────
            //
            // Contact is resolved by the SAME Newton loop, not by an outer loop around
            // it: the closure test is re-applied to the current iterate at every
            // iteration and the increment is converged only when the residual is small
            // AND the pairs that changed state carry no force. A nested loop — settle
            // Newton with a frozen set, then update the set — was tried first and is
            // WRONG here: the frozen set is the previous load level's, so the inner
            // Newton has to equilibrate a whole new load increment on a patch that is
            // too small, which on a bearing edge means driving a handful of pairs deep
            // into the plastic range and then asking Newton to converge on a nearly
            // singular tangent. Measured on the pin-on-edge gate: the nested form
            // declared a false collapse at 2 % of a load the semi-smooth form carries
            // in full. Because the penalty force k*g vanishes at g = 0 the residual is
            // continuous across an activation, so this is a semi-smooth Newton and not
            // a discontinuous switch, and below first yield ONE such iteration is the
            // exact solve for its own active set — i.e. it degenerates precisely into
            // fea_static_solve_contact's active-set loop.
            //
            // WHERE THE LADDER STARTS IS NOT ZERO. A contact interface at a small
            // fraction of its load is in a marginal regime the full-load problem never
            // visits: two or three pairs hold the part, the tangential stabilizer is
            // the only thing resisting its remaining rigid modes, and the active set
            // CHATTERS. That is not a plastic phenomenon — measured on the pin-on-edge
            // geometry, fea_static_solve_contact ITSELF reports converged=false at
            // 500 N and converges at every load from 1000 N up. Marching a plastic
            // ladder from zero therefore walks into a regime whose contact state has
            // no fixed point, fails the increment, halves the step, and lands deeper
            // in it — reporting a collapse at 1.5 % of a load the material carries
            // with 2 % plastic strain.
            //
            // So the ladder starts at FIRST YIELD, which it can do exactly because
            // below first yield the answer is the elastic one and no state has to be
            // integrated to reach it:
            //
            //   Phase 0  solve the whole load with an INFINITE yield stress. That is
            //            the linear-elastic contact solve, it converges wherever the
            //            elastic solver does, and it yields both the elastic peak
            //            equivalent stress q_max and a fully-formed contact set.
            //   lambda_1 = 0.95 * yield / q_max, clamped to (0, 1]. At lambda_1
            //            nothing has yielded yet, so one increment reaches it.
            //   Phase 1  the requested increments over [lambda_1, 1] — the only part
            //            of the path where the material state actually evolves.
            //
            // q_max <= yield means the load never reaches the yield surface at all: the
            // elastic answer IS the plastic answer, and it is returned as such with an
            // empty plastic state rather than re-derived by a ladder.
            //
            // A non-converging increment is HALVED and retried from the last committed
            // state (never from the failed iterate), down to 1/32 of the requested
            // step. Below that the structure is not stiffening again: it has formed a
            // collapse mechanism, and the honest answer is a refusal naming the load
            // fraction it carried, not the last Newton iterate's stress field.
            constexpr int kPlasticNewtonMax = 40;
            const double f_ref = std::max(ff.norm(), 1e-12);
            Eigen::VectorXd rhs(n_free), du_step(n_free);
            std::vector<double> u_cur(static_cast<std::size_t>(n_dof), 0.0);
            std::vector<double> u_committed(static_cast<std::size_t>(n_dof), 0.0);
            std::vector<double> u_try(static_cast<std::size_t>(n_dof), 0.0);
            // The seed the ladder above chose: the set a body that has to TRAVEL into
            // its seat needs on the iterations before the closure test can see the
            // seat at all (its pairs are still open, so closure alone would call the
            // model a mechanism and refuse a part that is merely on its way down).
            const std::vector<char> seed_active = contact_active;
            std::vector<char> active_committed = contact_active;
            std::vector<char> active_prev;
            std::vector<double> pair_gap(static_cast<std::size_t>(n_pairs), 0.0);
            int newton_total = 0, last_newton_iters = 0;
            double target = 1.0;  // the load fraction the current increment aims at
            std::string mech_error;

            // The active set the closure test implies at `u`, with the travel-seed
            // fallback. Returns the FORCE carried by the pairs whose state differs from
            // `active_prev`: a pair whose gap sits at 0 flips between iterations while
            // carrying k*g ~= 0 — the penalty force VANISHES at closure — so that flip
            // moves the residual by nothing and is not a state change worth another
            // iteration. Demanding a bit-identical set instead makes a pair resting
            // exactly on its seat chatter forever and the increment fail.
            auto refresh_active = [&](const std::vector<double>& u, int it,
                                      bool compare_prev, bool& used_seed,
                                      std::string& mech) -> double {
                used_seed = false;
                mech.clear();
                if (!contact_mode) return 0.0;
                for (int p = 0; p < n_pairs; ++p) {
                    const ContactPair& cp = pairs[static_cast<std::size_t>(p)];
                    const double rel = along_normal(cp, pair_opening(cp, u));
                    pair_gap[static_cast<std::size_t>(p)] = cp.gap0 + rel;
                    contact_active[static_cast<std::size_t>(p)] =
                        pair_gap[static_cast<std::size_t>(p)] < 0.0 ? 1 : 0;
                }
                if (!contact_mechanism_error(it).empty()) {
                    // Nothing the deformation has closed holds every body. Fall back to
                    // the ladder's seed, which is how a seated-but-not-yet-touching part
                    // travels in; if THAT is a mechanism too, the load really does pull
                    // the joint apart.
                    contact_active = seed_active;
                    for (int p = 0; p < n_pairs; ++p)
                        if (pair_gap[static_cast<std::size_t>(p)] >= 0.0 &&
                            load_directed[static_cast<std::size_t>(p)] &&
                            !load_closing[static_cast<std::size_t>(p)])
                            contact_active[static_cast<std::size_t>(p)] = 0;
                    mech = contact_mechanism_error(it);
                    if (!mech.empty()) return 0.0;
                    used_seed = true;
                }
                double flip = 0.0;
                if (compare_prev)
                    for (int p = 0; p < n_pairs; ++p)
                        if (contact_active[static_cast<std::size_t>(p)] !=
                            active_prev[static_cast<std::size_t>(p)])
                            flip += std::abs(pairs[static_cast<std::size_t>(p)].k *
                                             pair_gap[static_cast<std::size_t>(p)]);
                return flip;
            };
            // ||target*F - f_int(u)||, evaluated with the active set `u` itself
            // implies — a semi-smooth merit, continuous across an activation.
            auto residual_norm_at = [&](const std::vector<double>& u, int it) -> double {
                bool seed_used = false;
                std::string ignored;
                refresh_active(u, it, false, seed_used, ignored);
                if (!assemble_state(u, kResidual))
                    return std::numeric_limits<double>::quiet_NaN();
                double n2 = 0.0;
                for (int d = 0; d < n_dof; ++d) {
                    if (reduced[d] < 0 || roller[d]) continue;
                    const double v = target * nodal_forces[static_cast<std::size_t>(d)] -
                                     f_int[static_cast<std::size_t>(d)];
                    n2 += v * v;
                }
                return std::sqrt(n2);
            };

            // How far the loads have moved, each point weighed by its force.
            Eigen::VectorXd push(n_free), du_push(n_free);
            for (int d = 0; d < n_dof; ++d)
                if (reduced[d] >= 0) push(reduced[d]) = roller[d] ? 0.0 : nodal_forces[static_cast<std::size_t>(d)];
            const auto load_travel = [&](const std::vector<double>& u) {
                double sum = 0.0;
                for (int d = 0; d < n_dof; ++d)
                    if (reduced[d] >= 0) sum += push(reduced[d]) * u[static_cast<std::size_t>(d)];
                return sum;
            };

            enum class Inc { Converged, Separated, Stalled, Fatal };
            // One load increment, from the committed state to load fraction `t`. With `travel` the
            // loads move that far instead, from the movement in u_cur on, and `target` becomes the
            // load fraction it takes.
            auto run_increment = [&](double t, const double* travel = nullptr) -> Inc {
                target = t;
                if (!travel) u_cur = u_committed;
                contact_active = active_committed;
                active_prev.clear();
                mech_error.clear();
                bool have_prev = false;
                double best = std::numeric_limits<double>::infinity();
                int best_at = 0;
                for (int it = 1; it <= kPlasticNewtonMax; ++it) {
                    if (cancelled()) return Inc::Fatal;
                    last_newton_iters = it;
                    bool used_seed = false;
                    const double flip_force =
                        refresh_active(u_cur, it, have_prev, used_seed, mech_error);
                    if (!mech_error.empty()) return Inc::Separated;
                    active_prev = contact_active;
                    have_prev = true;
                    if (!assemble_state(u_cur, kTangent)) {
                        res.error =
                            "fea_static: element assembly failed on a degenerate "
                            "element during the plastic Newton loop";
                        return Inc::Fatal;
                    }
                    hold_rollers();
                    for (int d = 0; d < n_dof; ++d)
                        if (reduced[d] >= 0)
                            rhs(reduced[d]) =
                                roller[d] ? 0.0
                                          : target * nodal_forces[static_cast<std::size_t>(d)] -
                                                f_int[static_cast<std::size_t>(d)];
                    const double rnorm = rhs.norm();
                    int n_active_now = 0;
                    for (char c : contact_active) n_active_now += c ? 1 : 0;
                    prof.note("plastic newton lambda=%.5f it=%d |r|=%.6g (tol %.6g) "
                              "flip=%.6g active=%d%s",
                              target, it, rnorm, plastic_tol * f_ref, flip_force,
                              n_active_now, used_seed ? " [travel seed]" : "");
                    if (!std::isfinite(rnorm)) return Inc::Stalled;
                    // Past the collapse load the residual only grows, and the iterations left are
                    // wasted. Not with contact, where a pair that closes raises it on the way to
                    // the solution.
                    if (rnorm < best) {
                        best = rnorm;
                        best_at = it;
                    }
                    if (travel ? it > 20 || rnorm > 100.0 * std::max(1.0, target) * f_ref
                               : !contact_mode && (it - best_at >= 12 || (it > 1 && rnorm > f_ref)))
                        return Inc::Stalled;
                    if (rnorm <= plastic_tol * f_ref && flip_force <= plastic_tol * f_ref &&
                        (!travel || std::abs(load_travel(u_cur) - *travel) <= plastic_tol * std::abs(*travel))) {
                        // Converged. If the set that carried it is the travel seed
                        // rather than the closure set, the parts have SEPARATED at this
                        // load: the seed's open pairs are holding the body in tension,
                        // which a unilateral contact cannot do.
                        if (used_seed) {
                            mech_error = contact_mechanism_error(it);
                            if (mech_error.empty())
                                mech_error =
                                    "fea_static: contact separated — the converged "
                                    "state is held only by pairs that are still OPEN, "
                                    "so nothing presses: the load pulls the parts "
                                    "apart. A unilateral contact carries compression "
                                    "only.";
                            return Inc::Separated;
                        }
                        return Inc::Converged;
                    }
                    ++newton_total;
                    if (!tangent_solve(rhs, du_step, travel ? &push : nullptr, &du_push)) return Inc::Stalled;
                    double more = 0.0;  // load
                    const double before = target;
                    if (travel) {
                        const double give = push.dot(du_push);
                        if (!(give > 0.0)) return Inc::Stalled;
                        more = (*travel - load_travel(u_cur) - push.dot(du_step)) / give;
                        du_step += more * du_push;
                    }
                    // Damping, not a merit line search. Below first yield the full step
                    // IS the exact solve for its own active set, so alpha = 1 is taken
                    // and the iteration is the elastic active-set loop; a plastic step
                    // that overshoots into a much worse residual is halved instead.
                    // Refusing to move at all when no alpha improves the residual would
                    // be worse than a bad step: activating a pair legitimately RAISES
                    // the residual on the way to the solution, and a strict-descent
                    // search on that merit crawls (measured: alpha collapsing to 1/256
                    // with the residual falling 1 % per iteration).
                    constexpr int kMaxBacktrack = 6;
                    double alpha = 1.0;
                    for (int ls = 0; ls < kMaxBacktrack; ++ls) {
                        for (int d = 0; d < n_dof; ++d)
                            u_try[static_cast<std::size_t>(d)] =
                                u_cur[static_cast<std::size_t>(d)] +
                                (reduced[d] >= 0 ? alpha * du_step(reduced[d]) : 0.0);
                        target = before + alpha * more;
                        bool finite = true;
                        for (double x : u_try) finite = finite && std::isfinite(x);
                        if (finite) {
                            const double try_norm = residual_norm_at(u_try, it);
                            if (std::isfinite(try_norm) &&
                                try_norm < 4.0 * std::max(rnorm, 0.05 * std::abs(more) * f_ref)) {
                                if (alpha < 1.0)
                                    prof.note("plastic newton it=%d damped alpha=%.4f "
                                              "(|r| %.6g -> %.6g)",
                                              it, alpha, rnorm, try_norm);
                                break;
                            }
                        }
                        alpha *= 0.5;
                    }
                    u_cur = u_try;
                    bool finite = true;
                    for (double x : u_cur) finite = finite && std::isfinite(x);
                    if (!finite) return Inc::Stalled;
                }
                return Inc::Stalled;
            };

            // The largest trial equivalent stress anywhere in the model at `u`, over the yield
            // limit of its own material there. Above 1 the metal yields.
            auto most_yield_used = [&](const std::vector<double>& u) -> double {
                double most = 0.0;
                std::array<Eigen::Vector3d, 10> ep;
                Eigen::Matrix<double, 6, 30> B;
                Eigen::Matrix<double, 30, 1> ue;
                for (int e = 0; e < n_tets; ++e) {
                    const int* tn = &tets[static_cast<std::size_t>(e) * stride];
                    const double own_yield = heterogeneous ? element_material(e).yield_mpa : plastic_yield;
                    for (int j = 0; j < stride; ++j) {
                        ep[static_cast<std::size_t>(j)] = node_pt(tn[j]);
                        for (int k = 0; k < 3; ++k)
                            ue(j * 3 + k) = u[static_cast<std::size_t>(tn[j]) * 3 + k];
                    }
                    for (int g = 0; g < plastic_ngp; ++g) {
                        double w = 0.0;
                        if (!fea_element_gauss_b(nodes_per_elem, ep.data(), g, B, w)) continue;
                        const Eigen::Matrix<double, 6, 1> s =
                            plastic_stress(e, g, B.leftCols(edof) * ue.head(edof));
                        const double p = (s(0) + s(1) + s(2)) / 3.0;
                        const double dd = (s(0) - p) * (s(0) - p) + (s(1) - p) * (s(1) - p) +
                                          (s(2) - p) * (s(2) - p) +
                                          2.0 * (s(3) * s(3) + s(4) * s(4) + s(5) * s(5));
                        const double hardened =
                            plastic_hardening * eq_plastic[static_cast<std::size_t>(e) * plastic_ngp + g];
                        most = std::max(most, std::sqrt(1.5 * dd) / (own_yield + hardened));
                    }
                }
                return most;
            };

            // ── Phase 0: the elastic predictor ───────────────────────────────
            stays_elastic = true;
            Inc pre = run_increment(1.0);
            stays_elastic = false;
            if (pre == Inc::Fatal) return res;
            if (pre == Inc::Separated) {
                res.error = mech_error;
                if (plastic_report)
                    plastic_report->newton_iterations_total = newton_total;
                if (contact_report && contact_mode)
                    contact_report->contact_iterations = last_newton_iters;
                return res;
            }
            if (pre == Inc::Stalled) {
                res.error =
                    "fea_static: the linear-elastic predictor for this elastic-plastic "
                    "study did not converge in " + std::to_string(kPlasticNewtonMax) +
                    " Newton iteration(s)" +
                    (contact_mode ? " — the contact active set never settled at full "
                                    "load, so no state is the solution. Reduce "
                                    "contact.penalty_scale (a very stiff penalty makes "
                                    "pairs chatter across the gap) or resolve the "
                                    "interface (contact.interface_size_mm). This is a "
                                    "contact-discretization failure, NOT plastic "
                                    "collapse: the material never reached its yield "
                                    "surface."
                                  : ". A linear-elastic model has no nonlinearity for "
                                    "Newton to fail on, so this is a conditioning "
                                    "failure — check mesh_quality for slivers.");
                if (plastic_report)
                    plastic_report->newton_iterations_total = newton_total;
                if (contact_report && contact_mode) {
                    contact_report->contact_iterations = last_newton_iters;
                    contact_report->converged = false;
                }
                return res;
            }
            const double yield_used = most_yield_used(u_cur);
            prof.note("plastic: elastic predictor peak equivalent stress %.4f of the yield "
                      "stress (%d Newton iteration(s))",
                      yield_used, newton_total);

            const std::vector<double> u_elastic = u_cur;
            // That step has just factored the stiffness of the metal before it yields, so the load at which such a part buckles costs little.
            // Metal that yields is softer, and the part then buckles sooner.
            if (contact_options.pressed && tet10 && solver_label == solver->label()) {
                std::vector<int> free = reduced;
                for (int d : roller_dofs) free[static_cast<std::size_t>(d)] = -1;
                const auto stiffness = [&](int e) { return element_material(e).C; };
                const auto again = [&](const Eigen::VectorXd& r) { return Eigen::VectorXd(solver->solve(r)); };
                if (pairs.empty())
                    res.large = large_movement(points, tets, free, n_free, contact_options.pressed->nodal_forces, stiffness, u_elastic, again,
                                               fea_solver_threads(n_free), contact_options.pressed->held_heat_mpa);
                const PressedPart part(points, tets, std::move(free), n_free, *contact_options.pressed, stiffness, u_elastic, fea_solver_threads(n_free));
                res.buckles_at = part.buckles_at(again, cancelled);
                prof.mark("buckling check");
            }
            double lambda = 0.0;
            int increments_done = 0;
            bool full_load = false, contact_settled = true;

            // ── The load at which the part collapses ─────────────────────────
            //
            // Near collapse a little more load moves the part a lot, and past it no load holds. So the
            // search sets how far the loads move and asks which load that takes. It levels off at the
            // collapse load, which by the theorems of limit analysis depends on neither the path nor
            // the elastic constants, so the steps may be long. Linear tetrahedra and hexahedra cannot
            // flow at constant volume: they carry 7 to 53 % too much or never level off.
            double collapse = -1.0;
            if (plastic_hardening == 0.0 && tet10 && yield_used > 0.0) {
                const std::vector<char> elastic_active = active_committed = contact_active;
                const int newton_before = newton_total, last_before = last_newton_iters;
                std::vector<double> u_before(u_committed.size(), 0.0);
                std::vector<double> flowed;
                double load = 0.95 / yield_used, travel = 0.0, before = 0.0, longer = 2.0;
                Inc st = run_increment(load);  // as far as it stays elastic
                int steps = 0;
                for (; collapse < 0.0 && steps < 20 && longer > 1.05; ++steps) {
                    if (st == Inc::Fatal) return cancelled() ? cancel_result() : res;
                    if (st == Inc::Converged) {
                        flowed = eq_plastic;
                        if (!assemble_state(u_cur, kCommit)) break;
                        const double reached = load_travel(u_cur);
                        prof.note("collapse search: loads x %.6f at travel %.5g, %d iterations", target, reached,
                                  last_newton_iters);
                        // Twice the travel takes less than 0.7 % more load: this is the collapse load.
                        if (travel > 0.0 && std::log(target / load) < 0.01 * std::log(reached / travel))
                            collapse = target;
                        if (travel > 0.0 && last_newton_iters <= 8) longer = std::min(2.0, longer * longer);
                        load = target;
                        before = std::exchange(travel, reached);
                        u_before = std::exchange(u_committed, u_cur);
                        active_committed = contact_active;
                        if (collapse > 0.0) break;
                    } else if (travel > 0.0) {
                        longer = std::sqrt(longer);
                    }
                    if (!(travel > 0.0)) break;
                    // It flows on as in the step before.
                    const double next = longer * travel, on = before > 0.0 ? (next - travel) / (travel - before) : 0.0;
                    for (std::size_t d = 0; d < u_cur.size(); ++d)
                        u_cur[d] = u_committed[d] + on * (u_committed[d] - u_before[d]);
                    st = run_increment(load, &next);
                }
                if (collapse > 0.0 && plastic_report) {
                    plastic_report->flow_work.assign(static_cast<std::size_t>(n_tets), 0.0);
                    for (std::size_t g = 0; g < eq_plastic.size(); ++g) {
                        const std::size_t e = g / static_cast<std::size_t>(plastic_ngp);
                        plastic_report->flow_work[e] += (eq_plastic[g] - flowed[g]) * gp_volume[g] *
                            (heterogeneous ? element_material(static_cast<int>(e)).yield_mpa : plastic_yield);
                    }
                    if (plasticity->only_collapse && collapse > 1.0) {
                        plastic_report->collapse_factor = collapse;
                        return res;
                    }
                }
                if (collapse > 0.0 && collapse <= 1.0) {
                    lambda = collapse;
                    increments_done = steps + 1;
                } else {
                    std::fill(u_committed.begin(), u_committed.end(), 0.0);
                    std::fill(eps_p.begin(), eps_p.end(), 0.0);
                    std::fill(eq_plastic.begin(), eq_plastic.end(), 0.0);
                    u_cur = u_elastic;
                    contact_active = active_committed = elastic_active;
                    newton_total = newton_before;
                    last_newton_iters = last_before;
                }
                prof.mark("plastic collapse search");
            }

            if (lambda > 0.0) {
                prof.note("plastic: the load is past the collapse load");
            } else if (yield_used <= 1.0) {
                // The load never reaches the yield surface: the elastic answer IS the
                // answer, with an empty plastic state. No ladder, no state to commit.
                u_committed = u_cur;
                active_committed = contact_active;
                lambda = 1.0;
                increments_done = 1;
                full_load = true;
                prof.note("plastic: wholly elastic — one increment, no plastic strain");
            } else {
                const double lambda1 = std::min(
                    1.0, std::max(1e-6, 0.95 / yield_used));
                // Start the ladder from the elastic predictor's own contact set: it is
                // the set at full load, which is the widest the path ever needs, and
                // seeding with it keeps the first increment out of the marginal regime.
                active_committed = contact_active;
                std::fill(u_committed.begin(), u_committed.end(), 0.0);
                double step = (1.0 - lambda1) / static_cast<double>(plastic_increments);
                const double min_step = step / 32.0;
                const int max_attempts = 16 * plastic_increments + 64;
                double next_target = lambda1;
                for (int attempt = 0; attempt < max_attempts && lambda < 1.0 - 1e-12;
                     ++attempt) {
                    if (cancelled()) return cancel_result();
                    const Inc st = run_increment(std::min(1.0, next_target));
                    if (st == Inc::Fatal) return res;
                    if (st == Inc::Separated) {
                        res.error = mech_error;
                        if (plastic_report) {
                            plastic_report->increments = increments_done;
                            plastic_report->newton_iterations_total = newton_total;
                            plastic_report->load_fraction = lambda;
                        }
                        if (contact_report && contact_mode)
                            contact_report->contact_iterations = last_newton_iters;
                        return res;
                    }
                    if (st == Inc::Converged) {
                        if (!assemble_state(u_cur, kCommit)) {
                            res.error =
                                "fea_static: plastic state commit failed on a "
                                "degenerate element";
                            return res;
                        }
                        u_committed = u_cur;
                        active_committed = contact_active;
                        lambda = std::min(1.0, next_target);
                        ++increments_done;
                        if (lambda >= 1.0 - 1e-12) full_load = true;
                        prof.note("plastic increment %d: lambda=%.5f (step %.5f), %d "
                                  "Newton iteration(s) so far",
                                  increments_done, lambda, step, newton_total);
                        next_target = lambda + step;
                    } else {
                        step *= 0.5;
                        contact_active = active_committed;
                        if (step < min_step) break;
                        next_target = lambda + step;
                        prof.note("plastic increment did not converge — retrying at "
                                  "step %.6f", step);
                    }
                }
            }
            u_cur = u_committed;
            contact_active = active_committed;
            prof.mark("plastic load steps");
            // Plastic-state statistics, measured on the COMMITTED state — they are
            // reported on the refusal too, because the load fraction and how far the
            // material got are the whole diagnosis of a collapse.
            double max_eq = 0.0, plastic_vol = 0.0, total_vol = 0.0;
            for (std::size_t i = 0; i < eq_plastic.size(); ++i) {
                max_eq = std::max(max_eq, eq_plastic[i]);
                total_vol += gp_volume[i];
                if (eq_plastic[i] > 0.0) plastic_vol += gp_volume[i];
            }
            // Nodal equivalent plastic strain: the mean of the incident elements' own
            // Gauss-point mean. It is the field a reader opens in ParaView; the peak
            // in the report stays the Gauss-point maximum above, which no averaging
            // can flatten.
            res.equivalent_plastic_strain.assign(static_cast<std::size_t>(n_nodes), 0.0);
            {
                std::vector<int> count(static_cast<std::size_t>(n_nodes), 0);
                for (int e = 0; e < n_tets; ++e) {
                    double sum = 0.0;
                    for (int g = 0; g < plastic_ngp; ++g)
                        sum += eq_plastic[static_cast<std::size_t>(e) * plastic_ngp + g];
                    const double mean = sum / static_cast<double>(plastic_ngp);
                    for (int j = 0; j < stride; ++j) {
                        const int nid = tets[static_cast<std::size_t>(e) * stride + j];
                        res.equivalent_plastic_strain[static_cast<std::size_t>(nid)] +=
                            mean;
                        ++count[static_cast<std::size_t>(nid)];
                    }
                }
                int yielded = 0;
                for (int i = 0; i < n_nodes; ++i) {
                    if (count[static_cast<std::size_t>(i)] > 0)
                        res.equivalent_plastic_strain[static_cast<std::size_t>(i)] /=
                            count[static_cast<std::size_t>(i)];
                    if (res.equivalent_plastic_strain[static_cast<std::size_t>(i)] > 0.0)
                        ++yielded;
                }
                if (plastic_report) plastic_report->yielded_nodes = yielded;
            }
            if (plastic_report) {
                plastic_report->increments = increments_done;
                plastic_report->newton_iterations_total = newton_total;
                plastic_report->converged = full_load;
                plastic_report->load_fraction = lambda;
                // A load that the last steps could not reach is at most a small step past collapse.
                plastic_report->collapse_factor = !full_load && tet10 && plastic_hardening == 0.0 ? lambda : collapse;
                plastic_report->max_equivalent_plastic_strain = max_eq;
                plastic_report->plastic_volume_mm3 = plastic_vol;
                plastic_report->plastic_fraction =
                    total_vol > 0.0 ? plastic_vol / total_vol : 0.0;
            }
            if (contact_report && contact_mode) {
                contact_report->contact_iterations = last_newton_iters;
                contact_report->converged = contact_settled && full_load;
            }
            if (!full_load && plastic_hardening > 0.0) {
                // Metal that gains strength has no collapse load, so this says nothing about the part.
                res.error =
                    "fea_static: the yielding steps stopped at " + std::to_string(lambda) +
                    " times the load without settling. That is the solver and no proof that the part gives way. Use more "
                    "load steps (plasticity max_increments) or smaller elements, or set hardening_mpa to 0 to get the load "
                    "at which it collapses.";
                return res;
            }
            if (!full_load) {
                res.error =
                    "fea_static: elastic-plastic collapse: the part cannot carry this load. It gives way at about " +
                    std::to_string(lambda) +
                    " times it, where the yielded metal reaches across a whole section. Reduce the load, make the part "
                    "stronger there, or give the material a plasticity hardening_mpa above 0 if it gains strength as it "
                    "yields. No stress is shown, because none balances this load.";
                return res;
            }
            uf.setZero(n_free);
            for (int d = 0; d < n_dof; ++d)
                if (reduced[d] >= 0)
                    uf(reduced[d]) = u_committed[static_cast<std::size_t>(d)];
            solved = true;
            res.solver = solver_label;
            // Taking the load off adds the elastic answer to the same load turned round, as long
            // as the stress that is left stays within the yield limit.
            if (!contact_mode && plastic_report) {
                res.permanent_displacement.resize(static_cast<std::size_t>(n_dof));
                for (std::size_t d = 0; d < u_committed.size(); ++d)
                    res.permanent_displacement[d] = u_committed[d] - u_elastic[d];
                double most = 0.0;
                for (std::size_t d = 0; d < u_committed.size(); d += 3)
                    most = std::max(most, std::hypot(res.permanent_displacement[d],
                                                     res.permanent_displacement[d + 1],
                                                     res.permanent_displacement[d + 2]));
                plastic_report->permanent_disp_mm = most;
                plastic_report->unloads_elastically = most_yield_used(res.permanent_displacement) <= 1.0 + 1e-6;
            }
        } else if (contact_mode) {
            // ── Unilateral contact ───────────────────────────────────────────
            // Kff (elements + bond ties) is the CACHED part: an iteration only rebuilds
            // the spring block Ks from the current active set and factors Kff + Ks. The
            // element assembly above never runs twice.
            //
            // Per active pair, with n̂ the pair normal and g = gap0 + n̂·(u_b - u_a):
            //   stiffness  k·(n̂ n̂ᵀ) on the (a,b) block, + kt·(I - n̂ n̂ᵀ) stabilization
            //   RHS        +k·gap0·n̂ at a, -k·gap0·n̂ at b   (the constant part of k·g)
            // so the solved pair carries the normal force k·g: negative (compressive)
            // while penetrating, positive (tensile — not allowed) once separated.
            // The pattern already carries every CANDIDATE pair, so K's sparsity is
            // invariant across the loop: an iteration restores the element+bond values
            // and adds only the ACTIVE springs. Usually we reuse one symbolic
            // analysis. For large LDLT systems the inactive links cost more in
            // extra fill at every step than reordering the active graph costs.
            const std::size_t knnz = static_cast<std::size_t>(Kff.nonZeros());
            std::vector<double> base_values(kval, kval + knnz);
            const SolverKind kind = requested_solver_kind();
            auto solver = iterative ? std::unique_ptr<FactorSolver>{}
                                    : make_solver(kind);
            std::optional<IccgSolver> iccg;
            if (iterative) iccg.emplace(points, tets, nodes_per_elem, reduced, Kff);
            bool block_ldlt = !iterative && kind == SolverKind::Ldlt && n_free >= 3 * 1024 && whole_bolts.empty();
            bool symbolic_ok = false;
            // From one step to the next only the stiffness between the contact nodes changes. The
            // in-tree solver keeps the rest of its factorization, where there is memory for it.
            // CHOLMOD repeats everything but can need a fraction of the work for it, so it gives
            // way only where most of the work is kept.
            std::vector<int> faces;
            uint64_t matrix = 0;
            bool can_keep = false;
            if (solver && kind == fea_factor_cache_detail::default_solver_kind()) {
                for (const ContactPair& cp : pairs)
                    for (const auto& [node, weight] : cp.opening)
                        for (int i = 0; i < 3; ++i)
                            if (const int row = reduced[static_cast<std::size_t>(node) * 3 + i]; row >= 0)
                                faces.push_back(row);
                if (contact_options.kept) matrix = matrix_key(Kff, faces);
                if (contact_options.kept && contact_options.kept->solver && contact_options.kept->matrix == matrix) {
                    solver = std::move(contact_options.kept->solver);
                    symbolic_ok = can_keep = true;
                    if (contact_report) contact_report->matrix_was_factored = true;
                    prof.note("contact: the factorization of the last solve goes on");
                } else if (contact_options.kept) {
                    contact_options.kept->solver.reset();
                }
            }
            if (solver && kind == fea_factor_cache_detail::default_solver_kind() && !symbolic_ok) {
                auto keeps = std::make_unique<fea_factor_cache_detail::SupernodalFactorSolver>();
                const SupernodalLLT& llt = keeps->llt;
                const double pays = kind == SolverKind::Supernodal ? 1.0 : 0.25;
                std::string why;
                if (keeps->llt.analyze(Kff, faces) &&
                    (llt.changing_work() < pays * llt.work()
                         ? chudware::governor::admit(
                               chudware::governor::process_rss_bytes() +
                                   (llt.factor_entries() + llt.update_entries_peak()) * sizeof(double),
                               "contact factorization", why)
                         : kind == SolverKind::Supernodal)) {
                    prof.note("contact faces: %.3g of %.3g multiplications per step, factor %.2f GB and %.2f GB beside it, %.2f GB before", llt.changing_work(),
                              llt.work(), llt.factor_entries() / 134217728.0, llt.update_entries_peak() / 134217728.0,
                              chudware::governor::process_rss_bytes() / 1073741824.0);
                    solver = std::move(keeps);
                    symbolic_ok = can_keep = true;
                }
            }
            if (solver && !block_ldlt && !symbolic_ok) symbolic_ok = solver->analyze(Kff);
            prof.mark("contact symbolic analyze");
            std::string solver_label;
            // With C the pulls of the bolts and D their stiffness, both of the next solve, (K - C D C') u = f has the answer
            // u = y + Z (1/D - C'Z)^-1 C'y, where K y = f and K Z = C.
            Eigen::MatrixXd ahead;
            Eigen::VectorXd ahead_k;
            if (bolts_ahead) {
                ahead = Eigen::MatrixXd::Zero(n_free, static_cast<Eigen::Index>(bolts.size()));
                ahead_k.resize(static_cast<Eigen::Index>(bolts.size()));
                for (std::size_t b = 0; b < bolts.size(); ++b) {
                    ahead_k(static_cast<Eigen::Index>(b)) = bolts[b].k_axial_next;
                    const BoltRows& pulls = bolts[b].in_matrix();
                    for (std::size_t i = 0; i < pulls.nodes.size(); ++i)
                        for (std::size_t c = 0; c < 3; ++c) {
                            const std::size_t d = static_cast<std::size_t>(pulls.nodes[i]) * 3 + c;
                            if (reduced[d] >= 0 && !roller[d]) ahead(reduced[d], static_cast<Eigen::Index>(b)) += pulls.rows[0][i][c];
                        }
                }
            }
            Eigen::MatrixXd ahead_moves;  // Z, of the matrix factored last
            Eigen::LLT<Eigen::MatrixXd> ahead_left;
            const auto find_next = [&] {
                Eigen::MatrixXd& z = ahead_moves;
                z.resize(ahead.rows(), ahead.cols());
                for (Eigen::Index b = 0; b < ahead.cols(); ++b) {
                    const Eigen::VectorXd one = solver->solve(ahead.col(b));
                    if (one.size() != n_free) return false;
                    z.col(b) = one;
                }
                // In parts of the give of the bolt: what is left is the share that the joint takes, 0 for a part that only
                // the bolt would hold.
                const Eigen::VectorXd root = ahead_k.cwiseSqrt();
                const Eigen::MatrixXd left = Eigen::MatrixXd::Identity(ahead.cols(), ahead.cols()) -
                                             root.asDiagonal() * (ahead.transpose() * z) * root.asDiagonal();
                ahead_left.compute(left);
                return ahead_left.info() == Eigen::Success && ahead_left.matrixLLT().diagonal().minCoeff() > 1e-3;
            };
            const auto take_out_next = [&](Eigen::VectorXd& u) {
                const Eigen::VectorXd root = ahead_k.cwiseSqrt();
                const Eigen::VectorXd pull = root.asDiagonal() * (ahead.transpose() * u);
                u += ahead_moves * (root.asDiagonal() * ahead_left.solve(pull));
                return u.allFinite();
            };
            auto solve_iteration = [&](const Eigen::VectorXd& rhs,
                                       Eigen::VectorXd& out) -> bool {
                const int nthreads = fea_solver_threads(n_free);
                apply_solver_thread_cap(nthreads);
                if (iterative) {
                    const bool solved_it = iccg->solve(Kff, rhs, out, cancel_token, res, whole_bolts);
                    solver_label = res.solver;
                    return solved_it;
                }
                if (block_ldlt) {
                    if (solve_contact_ldlt(Kff, rhs, out)) {
                        solver_label = "BlockLDLT(AMD)";
                        return true;
                    }
                    // Unsupported layout, pivot or residual. The original
                    // factorization and its fallback ladder handle this step
                    // and every subsequent step on the fixed pattern.
                    block_ldlt = false;
                    symbolic_ok = solver->analyze(Kff);
                }
                int steps = 0;
                const auto by = [&](FactorSolver& factor) {
                    const bool good = solve_with(whole_bolts, Kff, [&](const Eigen::VectorXd& b, Eigen::VectorXd& x) {
                        x = factor.solve(b);
                        return x.size() == n_free && (!bolts_ahead || take_out_next(x));
                    }, rhs, out, nthreads, steps);
                    if (!whole_bolts.empty()) prof.note("contact: %d steps for the whole seats of the bolts", steps);
                    return good;
                };
                if (symbolic_ok && solver->refactorize(Kff) && (!bolts_ahead || find_next()) && by(*solver)) {
                    solver_label = solver->label();
                    return true;
                }
                if (bolts_ahead) return false;  // the caller solves again without the next stiffness
                // This active set made the penalty-augmented system indefinite for the
                // leading factorization. Walk the SAME ladder the static path uses, on
                // this iteration only — the cached symbolic analysis above stays valid
                // for the next one, since the pattern never changed. And record the
                // verdict: the penalty-augmented system is SPD too whenever the active
                // set actually constrains every part, so a refusal here says the model
                // is a mechanism at solver precision, not that the solver is fussy.
                for (SolverKind k : {SolverKind::Ldlt, SolverKind::Lu}) {
                    auto alt = make_solver(k);
                    if (!alt->analyze(Kff) || !alt->factorize(Kff)) continue;
                    if (!by(*alt)) continue;
                    solver_label = std::string(alt->label()) + " (fallback: " +
                                   solver->label() + " reported a non-positive pivot)";
                    res.conditioning_warning =
                        "the strict Cholesky rejected the penalty-augmented contact "
                        "stiffness as not positive definite, so this active set leaves a "
                        "(near-)zero-stiffness mode: the contact set does not fully "
                        "constrain every part, or a sliver element carries the mode. The "
                        "displacements and contact forces reported are not trustworthy.";
                    return true;
                }
                return false;
            };

            std::vector<double> u_iter(static_cast<std::size_t>(n_dof), 0.0);
            std::vector<char> next_active(static_cast<std::size_t>(n_pairs), 0);
            // Retain the previous solved set to detect A -> B -> A. Released
            // pairs remember their state so marginal penetration cannot re-seat
            // them on the next solve (or simply one iteration later).
            std::vector<char> prev_prev_active;
            std::vector<char> released(static_cast<std::size_t>(n_pairs), 0);
            bool union_iteration = false;
            double interface_h = contact_options.interface_h_mm;
            if (!(interface_h > 0.0)) {
                std::vector<double> lengths;
                lengths.reserve(pairs.size());
                for (const auto& cp : pairs)
                    if (cp.area > 0.0) lengths.push_back(std::sqrt(cp.area));
                if (!lengths.empty()) {
                    const auto mid = lengths.begin() + lengths.size() / 2;
                    std::nth_element(lengths.begin(), mid, lengths.end());
                    interface_h = *mid;
                }
            }
            // 0.1% of the interface element size resolves opening/closing below
            // the mesh scale. The force band is 0.01% of the applied resultant
            // divided among the current active pairs: aggregate tolerated tension
            // cannot become a load-bearing support as the mesh is refined.
            const double tol_g = 1e-3 * interface_h;
            Eigen::Vector3d applied = Eigen::Vector3d::Zero();
            for (int i = 0; i < n_nodes; ++i)
                for (int d = 0; d < 3; ++d)
                    applied[d] += nodal_forces[static_cast<std::size_t>(i) * 3 + d];
            double clamp = 0.0;
            for (const FeaBolt& b : bolts) clamp += std::abs(b.preload_n) + std::abs(b.force_n);
            const double force_band = 1e-4 * (applied.norm() + clamp);
            if (contact_report) contact_report->hysteresis_tol_g_mm = tol_g;
            // A pair that is left out pushes nothing, however far it overlaps, and a pair that is
            // kept may pull. The state is right when both together are at most 0.01% of the load, or
            // of the pushes where those are larger (a squeeze has no resultant). A band on the
            // overlap alone would not do: 0.1% of an element at the push stiffness is often more
            // than the whole load.
            struct Pushes {
                double wrong = 0.0, right = 0.0;
                void add(double push, bool touching) {
                    (touching == (push > 0.0) ? right : wrong) += std::abs(push);
                }
            };
            const auto allowed = [&](const Pushes& all) {
                return std::isfinite(all.right) ? std::max(force_band, 1e-4 * all.right) : -1.0;
            };
            bool set_stable = false;
            Eigen::Vector3d low = Eigen::Vector3d::Constant(std::numeric_limits<double>::infinity());
            Eigen::Vector3d high = -low;
            for (int i = 0; i < n_nodes; ++i) {
                if (!meshed[static_cast<std::size_t>(i)]) continue;
                low = low.cwiseMin(node_pt(i));
                high = high.cwiseMax(node_pt(i));
            }
            const double size = (high - low).norm();
            // A bolted pair grips sideways only while it touches. At the rim of the clamped zone
            // neither state may then be right: with the grip the pair pulls, without it the pair
            // overlaps. It presses next to nothing there, and nothing grips without a press. So
            // a pair that has opened twice and overlaps again slides from then on. All sliding
            // pairs together may hold 1% of the pushes; the result is not taken with more.
            std::vector<char> opened(static_cast<std::size_t>(n_pairs), 0);
            std::vector<char> slides(static_cast<std::size_t>(n_pairs), 0);
            const int max_it = contact_options.max_iterations;
            int solves = 0;
            // Where a joint has all but opened, a few pairs with next to no push can go on changing
            // for ever. A round whose wrong pushes are small enough to take is kept, and the search
            // goes back to it as soon as a later round is worse or the rounds run out.
            struct Kept {
                Eigen::VectorXd u;
                std::vector<char> touching;
                std::vector<double> kt;
            } kept;
            const auto go_back = [&] {
                uf = std::move(kept.u);
                contact_active = std::move(kept.touching);
                for (std::size_t p = 0; p < pairs.size(); ++p) pairs[p].kt = kept.kt[p];
                set_stable = true;
                prof.note("contact: back to the last round that was good enough");
            };
            // With friction neither search below applies: which pairs touch, stick and slide is
            // found together (fea_friction.h).
            if (frictional) {
                FrictionProblem problem;
                problem.load = ff;
                problem.touching = contact_active;
                problem.max_passes = std::max(200, 8 * max_it);
                problem.load_size = applied.norm() + clamp;
                for (int d : roller_dofs)
                    if (reduced[d] >= 0) problem.held.push_back(reduced[d]);
                problem.travel_tolerance = tol_g;
                Eigen::Vector3d low = node_pt(tets.front()), high = low;
                for (int nid : tets) {
                    low = low.cwiseMin(node_pt(nid));
                    high = high.cwiseMax(node_pt(nid));
                }
                problem.model_size = (high - low).norm();
                for (const ContactPair& cp : pairs) {
                    FrictionPair fp;
                    for (const auto& [node, weight] : cp.opening)
                        fp.opening.emplace_back(reduced[static_cast<std::size_t>(node) * 3], weight);
                    fp.normal = {cp.n[0], cp.n[1], cp.n[2]};
                    fp.k = cp.k;
                    fp.mu = cp.mu;
                    fp.gap0 = fp.start_gap = cp.gap0;
                    problem.pairs.push_back(std::move(fp));
                }
                const FeaFrictionStart& start = contact_options.friction_start;
                if (!start.displacement.empty()) {
                    if (start.displacement.size() != points.size() || start.friction.size() != pairs.size()) {
                        res.error = "fea_static: the frictional state to start from belongs to another model";
                        return res;
                    }
                    problem.start.resize(n_free);
                    for (int d = 0; d < n_dof; ++d)
                        if (reduced[d] >= 0) problem.start(reduced[d]) = start.displacement[static_cast<std::size_t>(d)];
                    for (std::size_t p = 0; p < pairs.size(); ++p) {
                        FrictionPair& fp = problem.pairs[p];
                        const auto du = pair_opening(pairs[p], start.displacement);
                        const double rel = along_normal(pairs[p], du);
                        fp.start_gap = fp.gap0 + rel;
                        fp.start_slide = Eigen::Vector3d(du[0], du[1], du[2]) - rel * fp.normal;
                        fp.start_force = -Eigen::Vector3d::Map(start.friction[p].force_n.data());
                        fp.slip = start.friction[p].slip_mm;
                    }
                }
                problem.elastic_force = [&](const Eigen::VectorXd& u) {
                    std::memcpy(kval, base_values.data(), knnz * sizeof(double));
                    Eigen::VectorXd force = Kff * u;
                    whole_bolts.add(u, force);
                    return force;
                };
                problem.solve = [&](const std::vector<Eigen::Matrix3d>& blocks, const Eigen::VectorXd& rhs,
                                    Eigen::VectorXd& out) {
                    std::memcpy(kval, base_values.data(), knnz * sizeof(double));
                    for (std::size_t p = 0; p < pairs.size(); ++p)
                        for (const auto& [row, wr] : pairs[p].opening)
                            for (const auto& [col, wc] : pairs[p].opening)
                                for (int i = 0; i < 3; ++i)
                                    for (int j = 0; j < 3; ++j)
                                        add_touching(row, col, i, j, wr * wc * blocks[p](i, j));
                    return solve_iteration(rhs, out) && out.allFinite();
                };
                problem.next_pass = [&](int pass) {
                    if (cancelled()) return false;
                    if (contact_report) contact_report->contact_iterations = pass;
                    IterationProgress progress;
                    progress.index = pass;
                    report_iteration_progress("solve.contact", progress);
                    return true;
                };
                FrictionSolution found = solve_friction(problem);
                prof.mark("contact-friction");
                prof.note("friction: %d pass(es), %g N out of balance of %g N allowed", found.passes,
                          found.unbalanced, found.allowed);
                if (contact_report) {
                    contact_report->friction_unbalanced_n = found.unbalanced;
                    contact_report->friction_allowed_n = found.allowed;
                }
                using End = FrictionSolution::End;
                if (found.end == End::Cancelled) return cancel_result();
                if (found.end == End::SolverFailed) {
                    if (!iterative)
                        res.error = "fea_static: the friction solve could not factor its equations: the "
                                    "touching and sticking points do not hold every part.";
                    return res;
                }
                if (found.end == End::SlidAway) {
                    // The parts that went farthest are the ones nothing holds.
                    std::map<int, double> moved;
                    double farthest = 0.0;
                    for (int i = 0; i < n_nodes; ++i) {
                        const int at = reduced[static_cast<std::size_t>(i) * 3];
                        if (at < 0) continue;
                        const double size = found.u.segment<3>(at).norm();
                        double& most = moved[uf_find(base_parent, i)];
                        most = std::max(most, size);
                        farthest = std::max(farthest, size);
                    }
                    if (contact_report)
                        for (const auto& [root, size] : moved)
                            if (size > 0.5 * farthest) contact_report->loose_parts.push_back(root);
                    res.error = kSlidesAway;
                    return res;
                }
                if (found.end == End::NotSettled) {
                    char text[480];
                    std::snprintf(text, sizeof(text),
                                  "fea_static: the friction solve did not settle in %d passes, so there is no "
                                  "answer to report. %.4g N of the forces are out of balance (at most %.4g N may "
                                  "be), and the touching points still moved %.3g mm in the last pass (at most "
                                  "%.3g mm). The parts may be on the point of sliding.",
                                  found.passes, found.unbalanced, found.allowed, found.travel, tol_g);
                    res.error = text;
                    return res;
                }
                uf = std::move(found.u);
                solved = set_stable = true;
                for (std::size_t p = 0; p < pairs.size(); ++p) {
                    const FrictionPair& fp = problem.pairs[p];
                    contact_active[p] = fp.push > 0.0;
                    const Eigen::Vector3d on_b = -fp.start_force;
                    pairs[p].friction = {{on_b.x(), on_b.y(), on_b.z()}, fp.push, fp.slides, fp.slip};
                }
            }
            for (int iter = 1; !frictional && iter <= max_it; ++iter) {
                if (cancelled()) return cancel_result();
                solves = iter;
                if (contact_report) contact_report->contact_iterations = iter;
                // No maximum: it is a limit, and most studies settle in a fraction of it.
                IterationProgress progress;
                progress.index = iter;
                report_iteration_progress("solve.contact", progress);
                const int n_active = static_cast<int>(
                    std::count(contact_active.begin(), contact_active.end(), char{1}));
                const double tol_f = force_band / std::max(1, n_active);
                if (contact_report) contact_report->hysteresis_tol_f_n = tol_f;
                // (1) Mechanism gate on the CURRENT active set. A part whose contact has
                // fully separated is free to fly off; its "solution" is arbitrary.
                {
                    const std::string mech = contact_mechanism_error(iter);
                    if (!mech.empty()) {
                        res.error = mech;
                        return res;
                    }
                }
                // (2) Spring values for this active set. Restoring the element+bond
                // values first RELEASES every pair: an inactive pair contributes
                // exactly 0.0 stiffness and 0.0 rhs, so a separated pair can never pull
                // its partner back.
                std::memcpy(kval, base_values.data(), knnz * sizeof(double));
                Eigen::VectorXd ffc = ff;
                for (int p = 0; p < n_pairs; ++p) {
                    if (!contact_active[static_cast<std::size_t>(p)]) continue;
                    const ContactPair& cp = pairs[static_cast<std::size_t>(p)];
                    for (int i = 0; i < 3; ++i) {
                        for (int j = 0; j < 3; ++j) {
                            // k·n̂n̂ᵀ + kt·(I - n̂n̂ᵀ)
                            const double kij = (cp.k - cp.kt) * cp.n[i] * cp.n[j] +
                                               (i == j ? cp.kt : 0.0);
                            if (kij == 0.0) continue;
                            for (const auto& [row, wr] : cp.opening)
                                for (const auto& [col, wc] : cp.opening)
                                    add_touching(row, col, i, j, wr * wc * kij);
                        }
                        const double gap_force = cp.k * cp.gap0 * cp.n[i];
                        for (const auto& [node, weight] : cp.opening) {
                            const int row = reduced[node * 3 + i];
                            if (row >= 0 && !roller[static_cast<std::size_t>(node) * 3 + i])
                                ffc(row) -= weight * gap_force;
                        }
                    }
                }
                if (!solve_iteration(ffc, uf)) {
                    if (iterative) return res;  // preserve exact failure; never direct fallback
                    res.error =
                        "fea_static: contact iteration " + std::to_string(iter) +
                        " failed to factor the penalty-augmented system (singular): the "
                        "active contact set does not constrain every free part.";
                    return res;
                }
                prof.mark("contact-iteration");
                // (3) Compression-positive normal force is -k*g. Release only
                // below -tol_f; a released pair re-enters only past tol_g of
                // penetration. A union recovery solve only releases tensile pairs.
                // Sum the wrong pushes independently: retaining travel supports
                // or suppressing an update must never manufacture convergence.
                for (int d = 0; d < n_dof; ++d)
                    u_iter[static_cast<std::size_t>(d)] =
                        reduced[d] >= 0 ? uf(reduced[d]) : 0.0;
                int n_changed = 0;
                Pushes all;
                std::vector<int> left_out;  // released, yet overlapping again
                double slid = 0.0;
                for (int p = 0; p < n_pairs; ++p) {
                    const ContactPair& cp = pairs[static_cast<std::size_t>(p)];
                    const double rel = along_normal(cp, pair_opening(cp, u_iter));
                    const auto at = static_cast<std::size_t>(p);
                    const double gap = cp.gap0 + rel;
                    const double normal_force = -cp.k * gap;
                    const bool was_active = contact_active[at] != 0;
                    if (was_active || !(gap >= 0.0)) all.add(normal_force, was_active);
                    if (slides[at] && was_active) slid += std::abs(normal_force);
                    if (!was_active && gap < 0.0) left_out.push_back(p);
                    const char now = was_active ? normal_force >= -tol_f :
                        (!union_iteration && gap < -(released[at] ? tol_g : 0.0));
                    next_active[at] = now;
                    if (now != contact_active[at]) ++n_changed;
                }
                const bool travel_retained = n_changed > 0 && preserve_load_support(next_active);
                if (travel_retained) {
                    n_changed = 0;
                    for (int p = 0; p < n_pairs; ++p)
                        if (next_active[static_cast<std::size_t>(p)] !=
                            contact_active[static_cast<std::size_t>(p)]) ++n_changed;
                }
                prof.note("contact iteration %d: %d pair(s) changed state", iter, n_changed);
                solved = true;  // uf holds this iterate's solution
                const bool good = !travel_retained && all.wrong <= allowed(all) && slid <= 0.01 * all.right;
                if (n_changed == 0 && good) {
                    set_stable = true;
                    break;
                }
                if (good && !bolts.empty()) {
                    kept = {uf, contact_active, {}};
                    for (const ContactPair& cp : pairs) kept.kt.push_back(cp.kt);
                }
                if (kept.u.size() > 0 && (!good || iter == max_it)) {
                    go_back();
                    break;
                }
                if (n_changed == 0 && !travel_retained) {
                    // The search has stopped with pairs left out that should push. They are let
                    // back in and the search goes on.
                    for (int p : left_out) released[static_cast<std::size_t>(p)] = 0;
                }
                // Swapping whole sets of pairs is only for bolted faces, which the search below
                // does not model. Elsewhere one round shows whether the first guess holds.
                if (bolts.empty()) break;
                // Exhaustion is still a refusal, not an acceptance of the last
                // iterate. Keep its solved set for consistent reaction reporting.
                if (iter == max_it) break;
                union_iteration = false;
                if (next_active == prev_prev_active) {
                    for (int p = 0; p < n_pairs; ++p) {
                        const auto at = static_cast<std::size_t>(p);
                        next_active[at] = next_active[at] || contact_active[at];
                    }
                    union_iteration = true;
                    if (contact_report) ++contact_report->cycles_broken;
                    prof.note("contact: breaking active-set 2-cycle with a union solve");
                    prev_prev_active.clear();
                } else {
                    prev_prev_active = contact_active;
                }
                for (int p = 0; p < n_pairs; ++p) {
                    const auto at = static_cast<std::size_t>(p);
                    if (contact_active[at] && !next_active[at]) {
                        released[at] = 1;
                        if (opened[at] < 2) ++opened[at];
                    }
                    if (bolts.empty() || slides[at] || opened[at] < 2 || !next_active[at]) continue;
                    slides[at] = 1;
                    pairs[at].kt = std::min(pairs[at].kt, 1e-5 * pairs[at].k);
                }
                contact_active.swap(next_active);
            }
            // A pin can slide and spin in its bore and a plate can swing on its pin. Only the
            // stabilizing stiffness limits that motion, so its size means nothing. The largest rigid
            // motion that leaves the touching pairs as they are is taken out of `uf`: turning first,
            // because a swing about a pin also carries the part's middle along, while the travel into
            // the seat is real. "As they are" is to within 1e-3 of that motion: the mesh gives the
            // directions of the pushes to about 1e-4, so an exact test finds a long spin held, or free
            // about a wrong axis. The flattest taper in use, 1:50, is 2e-2.
            struct FreeMotion {
                double largest_mm = 0.0;
                double shift_n = 0.0;        // how much the pushes change with it
                std::vector<double> pushes;  // before
            };
            const auto take_out_free_motion = [&]() {
                FreeMotion out;
                const auto gaps = [&] {
                    for (int d = 0; d < n_dof; ++d)
                        u_iter[static_cast<std::size_t>(d)] = reduced[d] >= 0 ? uf(reduced[d]) : 0.0;
                    std::vector<double> at;
                    at.reserve(pairs.size());
                    for (const ContactPair& cp : pairs)
                        at.push_back(cp.gap0 + along_normal(cp, pair_opening(cp, u_iter)));
                    return at;
                };
                const std::vector<double> before = gaps();
                std::map<int, double> hardest;  // push of a pair, by group
                for (std::size_t p = 0; p < pairs.size(); ++p) {
                    out.pushes.push_back(std::max(0.0, -pairs[p].k * before[p]));
                    double& most = hardest[pairs[p].group];
                    most = std::max(most, out.pushes[p]);
                }
                struct Part { int row; Eigen::Vector3d low, high; std::vector<int> nodes; };
                std::map<int, Part> parts;
                const std::set<int>& held = fixed_roots;
                for (int i = 0; i < n_nodes; ++i) {
                    if (!meshed[static_cast<std::size_t>(i)]) continue;
                    const int root = uf_find(base_parent, i);
                    if (held.count(root)) continue;
                    const Eigen::Vector3d x = node_pt(i);
                    Part& part = parts.try_emplace(root,
                        Part{static_cast<int>(parts.size()) * 6, x, x, {}}).first->second;
                    part.low = part.low.cwiseMin(x);
                    part.high = part.high.cwiseMax(x);
                    part.nodes.push_back(i);
                }
                // Turning is counted as the travel at half the part's size, moments to match.
                const auto arm = [](const Part& part, const Eigen::Vector3d& x) {
                    return Eigen::Vector3d((x - 0.5 * (part.low + part.high)) /
                                           std::max(0.5 * (part.high - part.low).norm(), 1e-9));
                };
                const Eigen::Index rows = static_cast<Eigen::Index>(parts.size()) * 6;
                if (rows > 0 && rows <= 600) {
                    Eigen::VectorXd motion = Eigen::VectorXd::Zero(rows);
                    for (const auto& [root, part] : parts) {
                        Eigen::Matrix<double, 6, 6> square = Eigen::Matrix<double, 6, 6>::Zero();
                        Eigen::Matrix<double, 6, 1> right = Eigen::Matrix<double, 6, 1>::Zero();
                        for (int node : part.nodes) {
                            const Eigen::Vector3d r = arm(part, node_pt(node));
                            Eigen::Matrix<double, 3, 6> rigid;
                            rigid << 1, 0, 0, 0, r.z(), -r.y(), 0, 1, 0, -r.z(), 0, r.x(),
                                     0, 0, 1, r.y(), -r.x(), 0;
                            Eigen::Vector3d u;
                            for (int d = 0; d < 3; ++d) u(d) = uf(reduced[node * 3 + d]);
                            square += rigid.transpose() * rigid;
                            right += rigid.transpose() * u;
                        }
                        motion.segment<6>(part.row) = square.ldlt().solve(right);
                    }
                    // Each limit: `row` times the motion taken out is at most `closes`, and at least
                    // minus the slack where the pair holds.
                    struct Limit { std::vector<std::pair<int, RigidRow>> row; bool holds; double closes; };
                    std::vector<Limit> limits;
                    for (int d : roller_dofs)
                        if (const auto it = parts.find(uf_find(base_parent, d / 3)); it != parts.end())
                            limits.push_back({{{it->second.row, roller_row(d, arm(it->second, node_pt(d / 3)))}}, true, 0.0});
                    const auto opening_row = [&](const ContactPair& cp, const Eigen::Vector3d& way) {
                        std::map<int, RigidRow> row;
                        for (const auto& [node, weight] : cp.opening) {
                            const auto it = parts.find(uf_find(base_parent, node));
                            if (it == parts.end()) continue;
                            RigidRow& to = row.try_emplace(it->second.row, RigidRow::Zero()).first->second;
                            to.head<3>() += weight * way;
                            to.tail<3>() += weight * arm(it->second, node_pt(node)).cross(way);
                        }
                        return std::vector<std::pair<int, RigidRow>>(row.begin(), row.end());
                    };
                    for (std::size_t p = 0; p < pairs.size(); ++p) {
                        const ContactPair& cp = pairs[p];
                        const Eigen::Vector3d n(cp.n[0], cp.n[1], cp.n[2]);
                        auto row = opening_row(cp, n);
                        if (row.empty()) continue;
                        // A point that only just touches holds nothing back.
                        const bool holds = out.pushes[p] > 0.01 * hardest[cp.group];
                        limits.push_back({std::move(row), holds, std::max(before[p], 0.0)});
                        if (!holds || !(cp.mu > 0.0)) continue;
                        // Friction resists the two ways along the face.
                        const Eigen::Vector3d side = n.unitOrthogonal();
                        for (const Eigen::Vector3d& way : {side, Eigen::Vector3d(n.cross(side))})
                            limits.push_back({opening_row(cp, way), true, 0.0});
                    }
                    // Convex: the squared motion left over plus the squared excess over every limit.
                    constexpr double kFirm = 1e6;
                    Eigen::VectorXd weight = Eigen::VectorXd::Constant(rows, 1e-2);
                    for (Eigen::Index r = 0; r < rows; r += 6) weight.segment<3>(r + 3).setOnes();
                    // Only motions the holding pairs leave free are looked at. Otherwise a real tilt, which
                    // they hold, would trade sideways travel for a little more slack.
                    Eigen::MatrixXd hold = Eigen::MatrixXd::Zero(rows, rows);
                    for (const Limit& l : limits)
                        if (l.holds)
                            for (const auto& [a, row_a] : l.row)
                                for (const auto& [b, row_b] : l.row)
                                    hold.block<6, 6>(a, b) += row_a * row_b.transpose();
                    const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> modes(hold);
                    Eigen::Index n_free_modes = 0;
                    while (modes.info() == Eigen::Success && n_free_modes < rows &&
                           modes.eigenvalues()(n_free_modes) < 1e-6 * modes.eigenvalues()(rows - 1))
                        ++n_free_modes;
                    const Eigen::MatrixXd loose = modes.eigenvectors().leftCols(n_free_modes);
                    double slack = 0.0;
                    const auto excess = [&](const Limit& l, double value) {
                        return value > l.closes + slack ? value - l.closes - slack
                               : l.holds && value < -slack ? value + slack : 0.0;
                    };
                    const auto along = [](const Limit& l, const Eigen::VectorXd& x) {
                        double value = 0.0;
                        for (const auto& [at, row] : l.row) value += row.dot(x.segment<6>(at));
                        return value;
                    };
                    Eigen::VectorXd free = Eigen::VectorXd::Zero(rows);
                    const auto find_free = [&] {
                        for (int round = 0; round < 100; ++round) {
                            Eigen::MatrixXd curve = weight.asDiagonal();
                            Eigen::VectorXd down = weight.cwiseProduct(motion - free);
                            for (const Limit& l : limits) {
                                const double over = excess(l, along(l, free));
                                if (over == 0.0) continue;
                                for (const auto& [a, row_a] : l.row) {
                                    down.segment<6>(a) -= kFirm * over * row_a;
                                    for (const auto& [b, row_b] : l.row)
                                        curve.block<6, 6>(a, b) += kFirm * row_a * row_b.transpose();
                                }
                            }
                            const Eigen::VectorXd step =
                                loose * (loose.transpose() * curve * loose).ldlt().solve(loose.transpose() * down);
                            if (!step.allFinite()) break;
                            const auto rises = [&](double part_of) {
                                const Eigen::VectorXd x = free + part_of * step;
                                double value = -step.dot(weight.cwiseProduct(motion - x));
                                for (const Limit& l : limits) value += kFirm * excess(l, along(l, x)) * along(l, step);
                                return value > 0.0;
                            };
                            double part_of = 0.0, too_far = 1.0;
                            if (!rises(1.0)) part_of = 1.0;
                            for (int i = 0; i < 40 && part_of < 1.0; ++i)
                                (rises(0.5 * (part_of + too_far)) ? too_far : part_of) = 0.5 * (part_of + too_far);
                            free += part_of * step;
                            if (part_of * step.lpNorm<Eigen::Infinity>() <= 1e-3 * slack) break;
                        }
                    };
                    const auto travel_of = [&](const Eigen::VectorXd& x) {
                        double most = 0.0;
                        for (Eigen::Index r = 0; r < rows; r += 6)
                            most = std::max(most, x.segment<3>(r).norm() + x.segment<3>(r + 3).norm());
                        return most;
                    };
                    // The slack follows the motion found with it.
                    const double all_of_it = travel_of(motion);
                    slack = n_free_modes > 0 ? 1e-3 * all_of_it : 0.0;
                    for (int pass = 0; pass < 6 && slack > 0.0; ++pass) {
                        find_free();
                        const double next = 1e-3 * travel_of(free);
                        if (next > 0.8 * slack) break;
                        slack = next;
                    }
                    if (travel_of(free) > 0.01 * all_of_it) {  // less than that does not show
                        double largest = 0.0;
                        for (const auto& [root, part] : parts)
                            for (int node : part.nodes) {
                                const Eigen::Vector3d moved = free.segment<3>(part.row) +
                                    free.segment<3>(part.row + 3).cross(arm(part, node_pt(node)));
                                largest = std::max(largest, moved.norm());
                                for (int d = 0; d < 3; ++d)
                                    if (!roller[static_cast<std::size_t>(node) * 3 + d])
                                        uf(reduced[node * 3 + d]) -= moved(d);
                            }
                        if (std::isfinite(largest)) out.largest_mm = largest;
                        const std::vector<double> after = gaps();
                        for (std::size_t p = 0; p < pairs.size(); ++p)
                            out.shift_n += std::abs(std::max(0.0, -pairs[p].k * after[p]) - out.pushes[p]);
                    }
                }
                return out;
            };
            double free_motion_mm = 0.0;
            // A long free motion shifts even the pushes, whose directions are a little off. Then the state
            // is solved once more from where it is without that motion.
            std::vector<double> touching_pushes;  // before, when that is needed
            const auto clean_up = [&] {
                FreeMotion free = take_out_free_motion();
                free_motion_mm = free.largest_mm;
                Pushes all;
                for (const double push : free.pushes) all.add(push, true);
                const bool done = free.shift_n <= allowed(all);
                if (!done) touching_pushes = std::move(free.pushes);
                return done;
            };
            if (set_stable && !frictional && bolts.empty()) set_stable = clean_up();
            // The state looked for is the lowest energy of a convex function, so Newton steps cut
            // back to the lowest point along each step always get there. A weak spring on every
            // candidate ties each step to the state before it. It keeps a part that touches
            // nothing yet from flying off and carries no force once the steps die out. Not for
            // bolted faces: their grip acts only while they touch, so it has no energy to step down.
            //
            // At full stiffness a touching area shrinks to its real size over many steps. So the
            // springs start as soft as the load needs to close the widest gap, and get stiffer
            // with each step that fits. Soft springs find in a few steps where the parts meet.
            if (!frictional && !set_stable && bolts.empty()) {
                const auto add_pair = [&](const ContactPair& cp, double normal, double all_ways) {
                    for (int i = 0; i < 3; ++i)
                        for (int j = 0; j < 3; ++j) {
                            const double kij = normal * cp.n[i] * cp.n[j] + (i == j ? all_ways : 0.0);
                            for (const auto& [row, wr] : cp.opening)
                                for (const auto& [col, wc] : cp.opening)
                                    add_touching(row, col, i, j, wr * wc * kij);
                        }
                };
                const auto pull = [&](Eigen::VectorXd& to, const ContactPair& cp,
                                      const std::array<double, 3>& force) {
                    for (const auto& [node, weight] : cp.opening)
                        for (int i = 0; i < 3; ++i) {
                            const int row = reduced[node * 3 + i];
                            if (row >= 0 && !roller[static_cast<std::size_t>(node) * 3 + i])
                                to(row) += weight * force[static_cast<std::size_t>(i)];
                        }
                };
                const auto spread = [&](const Eigen::VectorXd& x) {
                    for (int d = 0; d < n_dof; ++d)
                        u_iter[static_cast<std::size_t>(d)] = reduced[d] >= 0 ? x(reduced[d]) : 0.0;
                };
                const auto openings = [&](const Eigen::VectorXd& x) {
                    spread(x);
                    Eigen::VectorXd out(n_pairs);
                    for (int p = 0; p < n_pairs; ++p) {
                        const ContactPair& cp = pairs[static_cast<std::size_t>(p)];
                        out(p) = along_normal(cp, pair_opening(cp, u_iter));
                    }
                    return out;
                };
                double to_close = 0.0, widest = 0.0;
                for (const ContactPair& cp : pairs) {
                    to_close += cp.k;
                    widest = std::max(widest, cp.gap0);
                }
                to_close *= widest;
                const double load = ff.lpNorm<1>();
                const double softest = load > 0.0 && load < to_close ? load / to_close : 1.0;
                double stiffness = softest;
                Eigen::VectorXd gap0(n_pairs), full_k(n_pairs), k(n_pairs), tie(n_pairs);
                for (int p = 0; p < n_pairs; ++p) {
                    const ContactPair& cp = pairs[static_cast<std::size_t>(p)];
                    gap0(p) = cp.gap0;
                    full_k(p) = cp.k;
                }
                Eigen::VectorXd at = uf, gap = gap0 + openings(at);
                const int first = solves + 1;
                int last = solves + std::max(50, max_it);
                bool tidied = false;
                Eigen::VectorXd anchor;  // the state without its free motion
                Eigen::VectorXd side = Eigen::VectorXd::Zero(n_pairs);
                // Springs along the touching faces hold the state there against the little load that
                // nothing resists.
                const auto settle_from_here = [&] {
                    tidied = true;
                    for (int p = 0; p < n_pairs; ++p)
                        side(p) = touching_pushes[static_cast<std::size_t>(p)] > 0.0 ? 1e-4 * full_k(p) : 0.0;
                    anchor = at = uf;
                    gap = gap0 + openings(at);
                };
                const auto along_face = [&](const ContactPair& cp) {
                    std::array<double, 3> moved = pair_opening(cp, u_iter);
                    const double normal = along_normal(cp, moved);
                    for (std::size_t i = 0; i < 3; ++i) moved[i] -= normal * cp.n[i];
                    return moved;
                };
                if (!touching_pushes.empty()) {
                    stiffness = 1.0;
                    settle_from_here();
                }
                for (int iter = first; iter <= last && !set_stable; ++iter) {
                    if (cancelled()) return cancel_result();
                    if (contact_report) contact_report->contact_iterations = iter;
                    k = stiffness * full_k;
                    // Weak enough for the load to cross the widest gap in one step, but firmer while the
                    // pushes are far above the load: they point a little off, and would spin the part.
                    const double pushing = -k.dot(gap.cwiseMin(0.0));
                    const double excess = load > 0.0 ? std::max(1.0, pushing / load) : 1.0;
                    tie = std::clamp(0.01 * softest * excess, 1e-9, 1e-6) * full_k;
                    std::memcpy(kval, base_values.data(), knnz * sizeof(double));
                    Eigen::VectorXd tied = ff;
                    if (tidied) {
                        spread(anchor);
                        for (int p = 0; p < n_pairs; ++p) {
                            const ContactPair& cp = pairs[static_cast<std::size_t>(p)];
                            std::array<double, 3> force = along_face(cp);
                            for (double& f : force) f *= side(p);
                            pull(tied, cp, force);
                        }
                    }
                    spread(at);
                    for (int p = 0; p < n_pairs; ++p) {
                        const ContactPair& cp = pairs[static_cast<std::size_t>(p)];
                        std::array<double, 3> force = pair_opening(cp, u_iter);
                        for (double& f : force) f *= tie(p);
                        pull(tied, cp, force);
                    }
                    Eigen::VectorXd ffc = tied;
                    int n_active = 0;
                    for (int p = 0; p < n_pairs; ++p) {
                        const ContactPair& cp = pairs[static_cast<std::size_t>(p)];
                        contact_active[static_cast<std::size_t>(p)] = gap(p) < 0.0;
                        add_pair(cp, (gap(p) < 0.0 ? k(p) : 0.0) - side(p), tie(p) + side(p));
                        if (!(gap(p) < 0.0)) continue;
                        ++n_active;
                        const double f = -k(p) * cp.gap0;
                        pull(ffc, cp, {f * cp.n[0], f * cp.n[1], f * cp.n[2]});
                    }
                    if (!solve_iteration(ffc, uf)) {
                        if (iterative) return res;
                        break;
                    }
                    prof.mark("contact-iteration");
                    const Eigen::VectorXd step = uf - at;
                    const Eigen::VectorXd travel = gap0 + openings(uf) - gap;
                    Pushes all;
                    for (int p = 0; p < n_pairs; ++p) {
                        const double g = gap(p) + travel(p);
                        if (gap(p) < 0.0 || !(g >= 0.0)) all.add(-k(p) * g, gap(p) < 0.0);
                    }
                    // The weak ties still pull in proportion to the step.
                    set_stable = stiffness == 1.0 && travel.lpNorm<Eigen::Infinity>() <= tol_g &&
                        all.wrong <= allowed(all) && tie.dot(travel.cwiseAbs()) <= allowed(all);
                    prof.note("contact descent %d: %d pair(s) touch, gaps move %g mm, %g N wrong at %g of the "
                              "stiffness", iter, n_active, travel.lpNorm<Eigen::Infinity>(), all.wrong, stiffness);
                    if (set_stable) {
                        const std::string mech = contact_mechanism_error(iter);
                        if (!mech.empty()) {
                            res.error = mech;
                            return res;
                        }
                        if (tidied) {
                            // Those springs may hold the share of the load the statics let pass.
                            spread(uf - anchor);
                            double holds = 0.0;
                            for (int p = 0; p < n_pairs; ++p) {
                                const auto moved = along_face(pairs[static_cast<std::size_t>(p)]);
                                holds += side(p) * std::hypot(moved[0], moved[1], moved[2]);
                            }
                            set_stable = holds <= 0.1 * std::max(load, all.right);
                            break;
                        }
                        if (clean_up()) break;
                        settle_from_here();
                        last = iter + 25;
                        set_stable = false;
                        continue;
                    }
                    // d(energy)/ds along the step rises with s; the pairs add their own push.
                    Eigen::VectorXd held = Kff * at, bent = Kff * step;
                    whole_bolts.add(at, held);
                    whole_bolts.add(step, bent);
                    double slope = step.dot(held - tied), curve = step.dot(bent);
                    for (int p = 0; p < n_pairs; ++p)
                        if (gap(p) < 0.0) {
                            slope -= k(p) * travel(p) * (gap(p) - gap0(p));
                            curve -= k(p) * travel(p) * travel(p);
                        }
                    const auto rises = [&](double s) {
                        double value = slope + s * curve;
                        for (int p = 0; p < n_pairs; ++p)
                            value += k(p) * travel(p) * std::min(0.0, gap(p) + s * travel(p));
                        return value > 0.0;
                    };
                    double part = 0.0, too_far = 1.0;
                    if (!rises(1.0)) part = 1.0;
                    for (int i = 0; i < 60 && part < 1.0; ++i)
                        (rises(0.5 * (part + too_far)) ? too_far : part) = 0.5 * (part + too_far);
                    // Where nothing stops it the exact step is 1, which rounding can miss.
                    const bool runs_away = part > 0.999 && !((at + step).lpNorm<Eigen::Infinity>() <= size);
                    if (runs_away && stiffness == 1.0) {  // nothing stops it
                        for (int p = 0; p < n_pairs; ++p)
                            contact_active[static_cast<std::size_t>(p)] = gap(p) + travel(p) < 0.0;
                        res.error = contact_mechanism_error(iter);
                        if (res.error.empty()) res.error = kTipsOver;
                        return res;
                    }
                    // Springs that soft may just not hold it, so stiffer ones try from the same place.
                    if (!runs_away) {
                        at += part * step;
                        gap += part * travel;
                    }
                    // How much of a step to take is rounding alone where the step is.
                    if (part > 0.5 || travel.lpNorm<Eigen::Infinity>() <= tol_g)
                        stiffness = std::min(1.0, 10.0 * stiffness);
                }
                for (ContactPair& cp : pairs) cp.kt = 0.0;  // no sideways hold is left in this state
            }
            if (contact_report) {
                contact_report->converged = set_stable;
                contact_report->slides = std::move(slides);
            }
            if (!(uf.lpNorm<Eigen::Infinity>() <= size)) {
                res.error = kTipsOver;
                return res;
            }
            if (set_stable && frictional && bolts.empty()) free_motion_mm = take_out_free_motion().largest_mm;
            if (contact_report) contact_report->free_motion_mm = free_motion_mm;
            if (contact_options.stress_rate && set_stable) {
                // For a small change of the load the points that stick hold on. The ones that slide give way along their path. Across it
                // friction turns to where they go, which is a spring of its force over the slip. Without that it would twist a post off its base.
                std::vector<Eigen::Matrix3d> across(frictional ? pairs.size() : 0, Eigen::Matrix3d::Zero());
                for (std::size_t p = 0; p < across.size(); ++p) {
                    const ContactFriction& state = pairs[p].friction;
                    if (!contact_active[p]) continue;
                    if (!state.slides) pairs[p].kt = pairs[p].k;
                    const Eigen::Vector3d force = Eigen::Vector3d::Map(state.force_n.data()), n = Eigen::Vector3d::Map(pairs[p].n);
                    if (!state.slides || !(force.norm() > 0.0)) continue;
                    const Eigen::Vector3d way = n.cross(force).normalized();
                    across[p] = std::min(pairs[p].k, force.norm() / std::max(state.slip_mm, 1e-12)) * way * way.transpose();
                }
                std::vector<double> loads = nodal_forces;
                add_bolt_pull(bolts, -1.0, loads);  // the bolts are tight already
                Eigen::VectorXd more = Eigen::VectorXd::Zero(n_free);
                for (int d = 0; d < n_dof; ++d)
                    if (reduced[d] >= 0 && !roller[d]) more(reduced[d]) = loads[static_cast<std::size_t>(d)];
                // What keeps touching points from sliding. Usual: the small spring of the solve, or friction. That spring is stiffer than a slender
                // post that sways, so the buckling check has one of a hundredth of the load over the size of the model: at most 1 % of the factor.
                // Grip: they do not slide at all.
                enum class Hold { Usual, Friction, Nothing, Grip };
                Eigen::Vector3d low = node_pt(tets.front()), high = low;
                for (int nid : tets) {
                    low = low.cwiseMin(node_pt(nid));
                    high = high.cwiseMax(node_pt(nid));
                }
                double slack = 0.01 * (applied.norm() + clamp) / (high - low).norm() /
                                     static_cast<double>(std::max<std::ptrdiff_t>(1, std::count(contact_active.begin(), contact_active.end(), true)));
                // The movement under `rhs`, as a rule per load, while the active pairs with a gap of at most `gap` touch. Returns the largest, NaN
                // where there is none.
                const auto moves = [&](double gap, std::vector<double>& out, const Eigen::VectorXd& rhs, Hold hold = Hold::Usual) {
                    std::memcpy(kval, base_values.data(), knnz * sizeof(double));
                    for (std::size_t p = 0; p < pairs.size(); ++p) {
                        if (!contact_active[p]) continue;
                        const ContactPair& cp = pairs[p];
                        const double push = cp.gap0 <= gap ? cp.k : 1e-8 * cp.k;
                        const double grip = hold == Hold::Usual      ? std::max(cp.kt, 1e-6 * cp.k)
                                            : hold == Hold::Friction ? std::max(cp.kt, slack)
                                            : hold == Hold::Grip     ? cp.k
                                                                     : slack;
                        const double sideways = std::min(1.0, grip / cp.k) * push;
                        for (int i = 0; i < 3; ++i)
                            for (int j = 0; j < 3; ++j)
                                for (const auto& [row, wr] : cp.opening)
                                    for (const auto& [col, wc] : cp.opening)
                                        add_touching(row, col, i, j,
                                                     wr * wc * ((push - sideways) * cp.n[i] * cp.n[j] + (i == j ? sideways : 0.0) +
                                                                (across.empty() || hold == Hold::Nothing || hold == Hold::Grip ? 0.0 : across[p](i, j) * push / cp.k)));
                    }
                    Eigen::VectorXd rate;
                    if (!solve_iteration(rhs, rate) || !rate.allFinite()) return std::numeric_limits<double>::quiet_NaN();
                    out.assign(static_cast<std::size_t>(n_dof), 0.0);
                    for (int d = 0; d < n_dof; ++d)
                        if (reduced[d] >= 0) out[static_cast<std::size_t>(d)] = rate(reduced[d]);
                    return rate.lpNorm<Eigen::Infinity>();
                };
                const double most = moves(std::numeric_limits<double>::infinity(), movement_rate, more);
                bool closes = false;
                for (std::size_t p = 0; p < pairs.size(); ++p) closes = closes || (contact_active[p] && pairs[p].gap0 > tol_g);
                // The matrix is that of the parts as they touch under the load. Stress from tight bolts and from before a gap closed does
                // not grow with the load. With m the factor for all stress and l that for the stress of more load alone, K + G + s G' has no
                // buckled shape below s = l (1 - 1/m), and exactly there when both stresses are the same.
                const int nthreads = fea_solver_threads(n_free);
                std::vector<int> free = reduced;
                for (int d : roller_dofs) free[static_cast<std::size_t>(d)] = -1;
                const auto stiffness = [&](int e) { return element_material(e).C; };
                const auto factor_for = [&](const std::vector<double>& moved) -> std::optional<double> {
                    const PressedPart part(points, tets, free, n_free, *contact_options.pressed, stiffness, moved, nthreads);
                    if (iterative) {
                        if (!iccg->coarser()) return std::nullopt;
                        return part.buckles_at(Kff, [&](const Eigen::MatrixXd& r, Eigen::MatrixXd& z) { iccg->coarser()->apply(Kff, r, z); },
                                               cancelled);
                    }
                    if (solver_label != solver->label()) return std::nullopt;
                    // Each bolt holds a sample of the nodes under its head here, as stiff as it is. `uf` has the whole of them.
                    return part.buckles_at([&](const Eigen::VectorXd& r) { return Eigen::VectorXd(solver->solve(r)); }, cancelled);
                };
                // Another solve with the matrix of the last one.
                const auto again = [&](const Eigen::VectorXd& r) -> Eigen::VectorXd {
                    if (!iterative) return solver->solve(r);
                    return solve_by_steps(Kff, [&](const Eigen::MatrixXd& b, Eigen::MatrixXd& x) { iccg->coarser()->apply(Kff, b, x); }, r, cancelled,
                                          nthreads);
                };
                const auto everywhere = [&](const Eigen::VectorXd& u) {
                    std::vector<double> out(static_cast<std::size_t>(n_dof), 0.0);
                    for (int d = 0; d < n_dof; ++d)
                        if (free[d] >= 0) out[d] = u(free[d]);
                    return out;
                };
                const auto buckles_with = [&](Hold hold) -> std::optional<double> {
                    std::vector<double> moved = everywhere(uf), rate = movement_rate;
                    if (hold == Hold::Nothing) {
                        // The sideways forces of the solve would stay as they are while a post turns, and turn it on. So they are let go first.
                        Eigen::VectorXd sideways = Eigen::VectorXd::Zero(n_free);
                        for (std::size_t p = 0; p < pairs.size(); ++p) {
                            const ContactPair& cp = pairs[p];
                            if (!contact_active[p]) continue;
                            Eigen::Vector3d force = -Eigen::Vector3d::Map(cp.friction.force_n.data());
                            if (!frictional) {
                                Eigen::Vector3d slid = Eigen::Vector3d::Zero();
                                const Eigen::Vector3d n = Eigen::Vector3d::Map(cp.n);
                                for (const auto& [node, weight] : cp.opening)
                                    if (const int at = reduced[static_cast<std::size_t>(node) * 3]; at >= 0) slid += weight * uf.segment<3>(at);
                                force = cp.kt * (slid - n.dot(slid) * n);
                            }
                            for (const auto& [node, weight] : cp.opening)
                                if (const int at = reduced[static_cast<std::size_t>(node) * 3]; at >= 0) sideways.segment<3>(at) += weight * force;
                        }
                        std::vector<double> let_go;
                        if (!std::isfinite(moves(std::numeric_limits<double>::infinity(), let_go, sideways, hold))) return std::nullopt;
                        for (int d = 0; d < n_dof; ++d)
                            if (free[d] >= 0) moved[d] += let_go[d];
                        if (closes) rate = everywhere(again(more));
                    } else if (hold == Hold::Friction) {
                        std::vector<double> unused;
                        if (!std::isfinite(moves(std::numeric_limits<double>::infinity(), unused, more, hold))) return std::nullopt;
                    } else if (hold == Hold::Grip) {
                        if (!std::isfinite(moves(std::numeric_limits<double>::infinity(), rate, more, hold))) return std::nullopt;
                    }
                    const std::optional<double> all = factor_for(moved);
                    if ((!closes && bolts.empty()) || !all || *all <= 1.0) return all;
                    const std::optional<double> further = factor_for(rate);
                    return further ? std::optional<double>(1.0 + *further * (1.0 - 1.0 / *all)) : std::nullopt;
                };
                // A part that lies loose on a face slides off as soon as that face tilts. The check finds that as a shape held by nothing but `slack`,
                // whose factor grows with the root of it: 3.2 times for ten times the spring. That is a motion the study leaves out
                // (free_motion_mm) and not buckling, whose factor grows by less than 0.1. So then the parts are taken not to slide.
                const auto unless_loose = [&](Hold hold, const std::function<std::optional<double>(Hold)>& factor) {
                    const std::optional<double> found = factor(hold);
                    if (hold == Hold::Usual || !found || *found >= 15.0) return found;  // further off it changes no verdict
                    slack *= 10.0;
                    const std::optional<double> stiffer = factor(hold);
                    slack *= 0.1;
                    if (stiffer && *stiffer < 2.0 * *found) return found;
                    res.buckles_without_sliding = true;
                    return factor(Hold::Grip);
                };
                if (contact_options.pressed && tet10 && most > 0.0) {
                    // Tight bolts hold the faces they clamp. Whether that lasts is checked on its own.
                    res.buckles_at = unless_loose(frictional ? Hold::Friction : bolts.empty() ? Hold::Nothing : Hold::Usual, buckles_with);
                    if (frictional && bolts.empty()) res.buckles_without_friction = unless_loose(Hold::Nothing, buckles_with);
                    prof.mark("buckling check");
                    // Where the load closes a gap, or opens one, the whole balance is solved from the linear result on. Points that stay in touch keep
                    // what they carry sideways, and `grip` more per movement.
                    std::vector<double> usual;
                    for (const ContactPair& cp : pairs) usual.push_back(cp.kt);
                    const auto on_stops = [&](const std::function<double(const ContactPair&)>& grip, Hold hold) {
                        const Eigen::Map<const Eigen::SparseMatrix<double>> without(n_free, n_free, static_cast<Eigen::Index>(knnz), Kff.outerIndexPtr(),
                                                                                    Kff.innerIndexPtr(), base_values.data());
                        const auto apart = [&](const ContactPair& cp, const Eigen::VectorXd& u) {
                            Eigen::Vector3d by = Eigen::Vector3d::Zero();
                            for (const auto& [node, weight] : cp.opening)
                                for (int k = 0; k < 3; ++k)
                                    if (const int at = free[static_cast<std::size_t>(3 * node + k)]; at >= 0) by(k) += weight * u(at);
                            return by;
                        };
                        // What point p carries sideways after moving on. What it held before fades with the pressure on it. With Hold::Friction it slides
                        // where that is more than friction holds.
                        const auto sideways = [&](std::size_t p, double was, double is, const Eigen::Vector3d& slid) -> Eigen::Vector3d {
                            if (is >= 0.0) return Eigen::Vector3d::Zero();
                            const ContactPair& cp = pairs[p];
                            const Eigen::Vector3d n = Eigen::Vector3d::Map(cp.n), before = frictional ? Eigen::Vector3d::Zero().eval() : apart(cp, uf);
                            const Eigen::Vector3d held = frictional ? Eigen::Vector3d(-Eigen::Vector3d::Map(cp.friction.force_n.data()))
                                                                    : Eigen::Vector3d(usual[p] * (before - n.dot(before) * n));
                            const Eigen::Vector3d both = (was < 0.0 ? std::min(1.0, is / was) : 0.0) * held + grip(cp) * (slid - n.dot(slid) * n);
                            const double most = hold == Hold::Friction ? cp.mu * -is * cp.k : std::numeric_limits<double>::infinity();
                            return both.norm() > most ? Eigen::Vector3d(most / both.norm() * both) : both;
                        };
                        const auto rest = [&](const Eigen::VectorXd& u) {
                            const Eigen::VectorXd more_moved = u - uf;
                            Eigen::VectorXd out = without * more_moved;
                            whole_bolts.add(more_moved, out);
                            for (std::size_t p = 0; p < pairs.size(); ++p) {
                                const ContactPair& cp = pairs[p];
                                const Eigen::Vector3d n = Eigen::Vector3d::Map(cp.n), slid = apart(cp, more_moved);
                                const double was = cp.gap0 + n.dot(apart(cp, uf)), is = was + n.dot(slid);
                                if (was >= 0.0 && is >= 0.0) continue;
                                const Eigen::Vector3d force = cp.k * (std::min(is, 0.0) - std::min(was, 0.0)) * n + sideways(p, was, is, slid) -
                                                              sideways(p, was, was, Eigen::Vector3d::Zero());
                                for (const auto& [node, weight] : cp.opening)
                                    for (int k = 0; k < 3; ++k)
                                        if (const int at = free[static_cast<std::size_t>(3 * node + k)]; at >= 0) out(at) += weight * force(k);
                            }
                            return out;
                        };
                        std::vector<char> touching(contact_active.begin(), contact_active.end());
                        const auto renew = [&](const Eigen::VectorXd& u) {
                            std::vector<char> now(pairs.size());
                            for (std::size_t p = 0; p < pairs.size(); ++p) now[p] = pairs[p].gap0 + Eigen::Vector3d::Map(pairs[p].n).dot(apart(pairs[p], u)) < 0.0;
                            if (now == touching) return false;
                            touching = now;
                            std::swap_ranges(now.begin(), now.end(), contact_active.begin());
                            std::vector<double> unused;
                            const double most_moved = moves(std::numeric_limits<double>::infinity(), unused, more, hold);
                            std::swap_ranges(now.begin(), now.end(), contact_active.begin());
                            return std::isfinite(most_moved);
                        };
                        const double load_n = load_besides_heat(points, tets, loads, contact_options.pressed->held_heat_mpa);
                        std::optional<LargeMovement> out = solved_large_movement(points, tets, free, n_free, stiffness, uf, rest, false, again, renew, contact_options.pressed->held_heat_mpa, load_n, nthreads, uf);
                        if (out && !out->more_mm.empty())
                            for (std::size_t p = 0; p < pairs.size(); ++p) {
                                const std::array<double, 3> by = pair_opening(pairs[p], out->more_mm);
                                const Eigen::Vector3d n = Eigen::Vector3d::Map(pairs[p].n), slid = Eigen::Vector3d::Map(by.data());
                                const double was = pairs[p].gap0 + n.dot(apart(pairs[p], uf));
                                out->grip_n.push_back(sideways(p, was, was + n.dot(slid), slid));
                            }
                        res.large_unknown = !out;
                        return out;
                    };
                    // Where the same points stay in touch, the whole balance betters the estimate from one shape. They hold like in that estimate.
                    const auto better = [&](const std::function<double(const ContactPair&)>& grip) {
                        if (!res.large || (std::abs(res.large->share - 1.0) <= 0.02 && !pressed_hard(res.buckles_at))) return;
                        const Eigen::Map<const Eigen::SparseMatrix<double>> without(n_free, n_free, static_cast<Eigen::Index>(knnz), Kff.outerIndexPtr(),
                                                                                    Kff.innerIndexPtr(), base_values.data());
                        Eigen::VectorXd from = uf, start;
                        for (int d = 0; !res.large->linear_mm.empty() && d < n_dof; ++d)
                            if (free[d] >= 0) from(free[d]) = contact_options.tightened_mm[static_cast<std::size_t>(d)] + res.large->linear_mm[static_cast<std::size_t>(d)];
                        start = from;
                        for (int d = 0; d < n_dof; ++d)
                            if (free[d] >= 0 && !res.large->more_mm.empty()) start(free[d]) += res.large->more_mm[static_cast<std::size_t>(d)];
                        const auto rest = [&](const Eigen::VectorXd& u) {
                            const Eigen::VectorXd more_moved = u - from;
                            Eigen::VectorXd out = without * more_moved;
                            whole_bolts.add(more_moved, out);
                            for (std::size_t p = 0; p < pairs.size(); ++p) {
                                if (!contact_active[p]) continue;
                                Eigen::Vector3d by = Eigen::Vector3d::Zero();
                                for (const auto& [node, weight] : pairs[p].opening)
                                    for (int k = 0; k < 3; ++k)
                                        if (const int at = free[static_cast<std::size_t>(3 * node + k)]; at >= 0) by(k) += weight * more_moved(at);
                                const Eigen::Vector3d n = Eigen::Vector3d::Map(pairs[p].n), across = n.dot(by) * n;
                                const Eigen::Vector3d force = pairs[p].k * across + grip(pairs[p]) * (by - across);
                                for (const auto& [node, weight] : pairs[p].opening)
                                    for (int k = 0; k < 3; ++k)
                                        if (const int at = free[static_cast<std::size_t>(3 * node + k)]; at >= 0) out(at) += weight * force(k);
                            }
                            return out;
                        };
                        const double load_n = load_besides_heat(points, tets, loads, contact_options.pressed->held_heat_mpa);
                        auto whole = solved_large_movement(points, tets, free, n_free, stiffness, uf, rest, false, again, {}, contact_options.pressed->held_heat_mpa, load_n, nthreads, start);
                        if (!whole) return;
                        if (!res.large->linear_mm.empty()) {  // from here on beside the result that is shown, in which some of it slid
                            whole->linear_mm = everywhere(uf);
                            for (int d = 0; d < n_dof; ++d) whole->linear_mm[static_cast<std::size_t>(d)] -= free[d] >= 0 ? contact_options.tightened_mm[static_cast<std::size_t>(d)] : 0.0;
                        }
                        res.large = std::move(whole);
                    };
                    // A thin cover pulls at its bolts once it sags. The load alone moves the parts by `movement_rate` while the joint stays shut.
                    // Gaps that the tightening closed change nothing about that, and one that the load closes only little.
                    const auto joint_stays = [&] {
                        const std::vector<double>& tight = contact_options.tightened_mm;
                        if (tight.size() != movement_rate.size()) return false;
                        double largest = 0.0, off = 0.0;
                        for (int d = 0; d < n_dof; ++d) {
                            if (free[d] < 0) continue;
                            const double by_load = uf(free[d]) - tight[static_cast<std::size_t>(d)];
                            largest = std::max(largest, std::abs(by_load));
                            off = std::max(off, std::abs(by_load - movement_rate[static_cast<std::size_t>(d)]));
                        }
                        return off < 0.05 * largest;
                    };
                    if (!bolts.empty() && res.buckles_at && *res.buckles_at > 1.0 && contact_options.pressed->held_heat_mpa.empty()) {
                        const bool stays = !closes || joint_stays();
                        // Only what the bolts clamp holds a cover that stretches. It slides on a stop that the load presses it on.
                        std::map<int, bool> clamped;
                        if (contact_options.tightened_mm.size() == movement_rate.size())
                            for (const ContactPair& cp : pairs)
                                if (cp.gap0 + along_normal(cp, pair_opening(cp, contact_options.tightened_mm)) < 0.0) clamped[cp.group] = true;
                        for (ContactPair& cp : pairs) {
                            if (!clamped.count(cp.group)) cp.kt = 0.0;
                            else if (frictional) cp.kt = cp.k;  // the pull goes against the way the feet of a cover slid, so they grip again
                        }
                        if (frictional) moves(std::numeric_limits<double>::infinity(), movement_rate, more);
                        if (stays) {
                            res.large = large_movement(points, tets, free, n_free, loads, stiffness, movement_rate, again, nthreads);
                            if (!res.large && pressed_hard(res.buckles_at)) res.large.emplace();
                            if (frictional && res.large) res.large->linear_mm = movement_rate;
                            better([](const ContactPair& cp) { return cp.kt; });
                        } else {
                            res.large = on_stops([](const ContactPair& cp) { return std::max(cp.kt, 1e-6 * cp.k); }, Hold::Usual);
                        }
                        for (std::size_t p = 0; p < pairs.size(); ++p) pairs[p].kt = usual[p];
                        prof.mark("large-movement check");
                    }
                    // Without bolts a sheet can still be held by its supports while another part presses on it. Parts that only touch slide on
                    // each other as it stretches, so they do not hold it. Where they have to hold the linear result nothing can be said.
                    if (bolts.empty() && res.buckles_at && *res.buckles_at > 1.0) {
                        std::vector<double> loose;
                        const double largest = moves(std::numeric_limits<double>::infinity(), loose, more, Hold::Nothing);
                        const auto slides = [&](const ContactPair&) { return slack; };
                        if (std::isfinite(largest) && std::abs(largest - uf.lpNorm<Eigen::Infinity>()) < 0.05 * largest) {
                            res.large = large_movement(points, tets, free, n_free, loads, stiffness, loose, again, nthreads,
                                                       contact_options.pressed->held_heat_mpa);
                            if (!res.large && pressed_hard(res.buckles_at)) res.large.emplace();
                            better(slides);
                        } else if (closes && std::isfinite(largest)) {
                            Eigen::VectorXd left = more;  // of the load, once the parts that closed their gaps took theirs
                            for (std::size_t p = 0; p < pairs.size(); ++p)
                                if (contact_active[p])
                                    for (const auto& [node, weight] : pairs[p].opening)
                                        for (int k = 0; k < 3; ++k)
                                            if (const int at = free[static_cast<std::size_t>(3 * node + k)]; at >= 0) left(at) -= pairs[p].k * pairs[p].gap0 * weight * pairs[p].n[k];
                            const Eigen::VectorXd alone = again(left);
                            if (alone.size() == n_free && (alone - uf).lpNorm<Eigen::Infinity>() < 0.05 * uf.lpNorm<Eigen::Infinity>())
                                res.large = on_stops(slides, Hold::Nothing);
                        } else if (frictional && pressed_hard(res.buckles_at)) {  // friction alone holds the part, and the points that touch change as it bends
                            std::vector<double> unused;
                            if (std::isfinite(moves(std::numeric_limits<double>::infinity(), unused, more, Hold::Friction)))
                                res.large = on_stops([](const ContactPair& cp) { return cp.k; }, Hold::Friction);
                            res.large_unknown = false;  // near_buckling says so then
                        }
                        prof.mark("large-movement check");
                    }
                }
                if (!closes) movement_rate_start = movement_rate;
                else if (!(moves(tol_g, movement_rate_start, more) < 1e3 * most)) movement_rate_start.clear();
                // Until the first gap closes, the parts stand without the help of what they touch then.
                if (closes && contact_options.pressed && tet10 && bolts.empty() && !movement_rate_start.empty()) {
                    std::vector<double> loose;
                    double first = std::numeric_limits<double>::infinity();  // the load at which it closes
                    for (const ContactPair& cp : pairs) {
                        double closing = 0.0;  // per load
                        for (const auto& [node, weight] : cp.opening)
                            for (int k = 0; k < 3; ++k) closing -= weight * cp.n[k] * movement_rate_start[static_cast<std::size_t>(3 * node + k)];
                        if (cp.gap0 > tol_g && closing > 0.0) first = std::min(first, cp.gap0 / closing);
                    }
                    const auto alone = unless_loose(frictional ? Hold::Friction : Hold::Nothing, [&](Hold hold) -> std::optional<double> {
                        if (!std::isfinite(moves(tol_g, loose, more, hold))) return std::nullopt;
                        return factor_for(loose);
                    });
                    if (alone && *alone < first) {
                        res.buckles_at = alone;
                        res.buckles_before_touching = true;
                        res.large.reset();
                        res.large_unknown = false;
                    }
                    prof.mark("buckling check before touching");
                }
                if (frictional) {  // what slides at another load is not known, so there is no rate to go on with
                    for (ContactPair& cp : pairs) cp.kt = 0.0;
                    movement_rate.clear();
                    movement_rate_start.clear();
                }
                prof.mark("contact-stress-rate");
            }
            res.solver = solver_label;
            if (bolts_ahead && can_keep && contact_options.kept) {
                contact_options.kept->solver = std::move(solver);
                contact_options.kept->matrix = matrix;
            }
        } else {
            // ── One factorization path for every element order ────────────────
            // The SPD ladder from factor_and_solve. tet4 used to be pinned to SparseLU
            // for byte-identity with a Python/scipy oracle; that harness no longer
            // exists in the tree, and an LU of an SPD matrix costs both triangular
            // factors under an ordering chosen for pivoting rather than fill — measured
            // at 20.5 s / 1.37 GB where the supernodal Cholesky needs 0.9 s / 0.47 GB
            // on the same 93750-element tet4 system.
            const int nthreads = fea_solver_threads(n_free);
            apply_solver_thread_cap(nthreads);
            std::string label;
            prof.note("solver=%s (%d threads)", iterative ? res.solver.c_str() : make_solver(requested_solver_kind())->label(),
                      nthreads);
            bool spd_rejected = false;
            std::unique_ptr<FactorSolver> built;
            if (iterative) {
                IccgSolver iccg(points, tets, nodes_per_elem, reduced, Kff);
                if (!iccg.solve(Kff, ff, uf, cancel_token, res)) return res;
                label = res.solver;
                if (iccg.coarser()) {
                    const auto close = [&](const Eigen::MatrixXd& r, Eigen::MatrixXd& z) { iccg.coarser()->apply(Kff, r, z); };
                    find_limits(reduced, [&](const Eigen::VectorXd& r) { return solve_by_steps(Kff, close, r, cancelled, nthreads); }, Kff, close);
                }
            } else {
                built = factor_and_solve(Kff, ff, uf, label, spd_rejected);
                const auto again = [&](const Eigen::VectorXd& r) { return Eigen::VectorXd(built->solve(r)); };
                if (built && !spd_rejected) find_limits(reduced, again, again);
            }
            prof.mark("analyze+factorize+solve");
            if (!iterative && !built) {
                res.error = "fea_static: sparse factorization failed (singular system)";
                return res;
            }
            solved = true;
            res.solver = label;
            prof.note("solver used=%s  factor=%.1f MB", label.c_str(),
                      built ? static_cast<double>(built->factor_bytes()) / 1.048576e6 : 0.0);
            // A strict Cholesky refusing this matrix means the MODEL has a
            // (near-)zero-stiffness mode — see factor_and_solve. Say so, and localize
            // it: the usual carrier is an element sharing TWO CORNERS OR FEWER with
            // the rest of the mesh, which can rotate about that node or edge at zero
            // strain energy while every component/fixture check passes (the fragment
            // does reach a fixture, through the node it hangs from). A corner used by
            // only one element is NOT itself the defect — a tet apex nobody else uses
            // is fully constrained by its own element — so the count that matters is
            // the hanging elements, with the tip count kept only as context.
            if (spd_rejected) {
                std::vector<int> corner_valence(static_cast<std::size_t>(n_nodes), 0);
                const int corners = tet10 ? 4 : (hex8 ? 8 : 4);
                for (int e = 0; e < n_tets; ++e)
                    for (int j = 0; j < corners; ++j)
                        ++corner_valence[static_cast<std::size_t>(
                            tets[static_cast<std::size_t>(e) * stride + j])];
                int tips = 0;
                for (int i = 0; i < n_nodes; ++i)
                    if (corner_valence[static_cast<std::size_t>(i)] == 1) ++tips;
                int hanging = 0;
                int first_hanging = -1;
                for (int e = 0; e < n_tets && n_tets > 1; ++e) {
                    int shared = 0;
                    for (int j = 0; j < corners; ++j)
                        if (corner_valence[static_cast<std::size_t>(
                                tets[static_cast<std::size_t>(e) * stride + j])] > 1)
                            ++shared;
                    if (shared > 2) continue;
                    ++hanging;
                    if (first_hanging < 0) first_hanging = e;
                }
                res.conditioning_warning =
                    "the strict Cholesky rejected the reduced stiffness as not positive "
                    "definite. A linear-elastic reduced stiffness is positive definite by "
                    "construction, so this model has a (near-)zero-stiffness mode and the "
                    "displacement/stress/FoS it produced are NOT trustworthy — not even "
                    "with a small equilibrium residual, which stays small precisely in the "
                    "directions the load excites while the soft mode is unconstrained. " +
                    (hanging > 0
                         ? std::to_string(hanging) +
                               " element(s) share two corners or fewer with the rest of "
                               "the mesh (first: element " +
                               std::to_string(first_hanging) +
                               ") and can rotate about that node or edge at zero strain "
                               "energy — that is the mechanism. Re-mesh from geometry (the "
                               "mesher dissolves these) or delete them from an inline mesh."
                         : std::string("No element hangs by two corners or fewer, so look "
                                       "for a near-degenerate sliver, a fragment attached "
                                       "through a single edge of a higher-order element, or "
                                       "a fixture that pins too little to remove the "
                                       "rigid-body modes.")) +
                    " (" + std::to_string(tips) +
                    " corner(s) are used by exactly one element, which is ordinary in "
                    "itself and reported only as context.)";
                prof.note("conditioning: %s", res.conditioning_warning.c_str());
            }
            // Store prepared system for load-only reuse (governor-bounded).
            if (use_factor_cache) {
                auto ps = std::make_shared<PreparedSystem>();
                ps->reduced = std::move(reduced);
                ps->n_free = n_free;
                ps->n_dof = n_dof;
                ps->nnz = static_cast<std::size_t>(Kff.nonZeros());
                ps->factor_bytes = built->factor_bytes();
                ps->label = label;
                ps->conditioning_warning = res.conditioning_warning;
                ps->solver = std::move(built);
                const uint64_t need = static_cast<uint64_t>(ps->bytes());
                const uint64_t budget = factor_cache_budget();
                auto& cs = factor_cache_state();
                std::lock_guard<std::mutex> lk(cs.mtx);
                // An oversized or concurrently filled entry must not evict
                // unrelated solves. Keep the DOF map alive through scatter.
                if (need <= budget && cs.find(sys_key) == cs.lru.end()) {
                    cs.lru.emplace_front(sys_key, ps);
                    cs.resident += need;
                    ++cs.stats.stores;
                    prepared = std::move(ps);
                } else {
                    reduced = std::move(ps->reduced);
                }
                factor_cache_trim_locked(cs, budget);
            }
        }
        if (cancelled()) return cancel_result();
    }

    if (!solved) {
        res.error = "fea_static: sparse factorization failed (singular system)";
        return res;
    }

    // Scatter back to the full DOF vector (fixed DOFs stay zero).
    std::vector<double> expanded(n_dof, 0.0);
    {
        const auto& dofs = prepared ? prepared->reduced : reduced;
        for (int d = 0; d < n_dof; ++d)
            if (dofs[d] >= 0) expanded[d] = uf(dofs[d]);
    }
    // Release solve-only storage before the nodal and element output arrays.
    prepared.reset();
    std::vector<int>().swap(reduced);
    uf.resize(0);
    for (double x : expanded) {
        if (!std::isfinite(x)) {
            res.error = "fea_static: sparse solve produced non-finite displacement";
            return res;
        }
    }

    // Displacement + magnitude.
    res.displacement = std::move(expanded);
    const auto& u_full = res.displacement;
    res.disp_magnitude.assign(n_nodes, 0.0);
    for (int i = 0; i < n_nodes; ++i) {
        double x = u_full[i * 3], y = u_full[i * 3 + 1], z = u_full[i * 3 + 2];
        res.disp_magnitude[i] = std::sqrt(x * x + y * y + z * z);
    }

    // ── Support reactions (equilibrium evidence) ─────────────────────────────
    // R_d = (K u)_d - f_d on each constrained DOF. Only elements incident to a
    // fixed node contribute stiffness there, so K u is re-formed on that boundary
    // layer alone — a fraction of one assembly — instead of retaining the full
    // stiffness matrix (the assembled system is the REDUCED free-free block and
    // has no constrained rows to read). Internal forces self-equilibrate and the
    // free equations are satisfied exactly, so R + F is zero in exact arithmetic:
    // the reported error is the residual of the factorization, not a physical
    // imbalance. Parity-safe — nothing here touches res.displacement/von_mises.
    {
        std::vector<char> fixed_dof(static_cast<std::size_t>(n_dof), 0);
        std::vector<char> fixed_node(static_cast<std::size_t>(n_nodes), 0);
        for (int nid : fixed_nodes) {
            if (nid < 0 || nid >= n_nodes) continue;
            fixed_node[static_cast<std::size_t>(nid)] = 1;
            for (int k = 0; k < 3; ++k) fixed_dof[static_cast<std::size_t>(nid) * 3 + k] = 1;
        }
        // A roller support's reaction is its single constrained component.
        for (int d : roller_dofs) {
            fixed_node[static_cast<std::size_t>(d / 3)] = 1;
            fixed_dof[static_cast<std::size_t>(d)] = 1;
        }
        std::vector<double> f_int(static_cast<std::size_t>(n_dof), 0.0);
        const HexGauss8 hg;
        for (int e = 0; e < n_tets; ++e) {
            const int* tn = &tets[static_cast<std::size_t>(e) * stride];
            bool touches_fixed = false;
            for (int j = 0; j < stride; ++j)
                touches_fixed = touches_fixed || fixed_node[static_cast<std::size_t>(tn[j])];
            if (!touches_fixed) continue;
            auto scatter = [&](int nodes, const double* fe) {
                for (int j = 0; j < nodes; ++j)
                    for (int k = 0; k < 3; ++k) {
                        const std::size_t d = static_cast<std::size_t>(tn[j]) * 3 + k;
                        if (fixed_dof[d]) f_int[d] += fe[j * 3 + k];
                    }
            };
            if (hex8) {
                std::array<Eigen::Vector3d, 8> ep;
                for (int j = 0; j < 8; ++j) ep[j] = node_pt(tn[j]);
                Eigen::Matrix<double, 24, 1> ue, fe;
                for (int j = 0; j < 8; ++j)
                    for (int k = 0; k < 3; ++k) ue(j * 3 + k) = u_full[tn[j] * 3 + k];
                fe.setZero();
                for (int g = 0; g < 8; ++g) {
                    Eigen::Matrix<double, 6, 24> B;
                    double detJ;
                    if (!hex8_B_at(ep, hg.pt[g][0], hg.pt[g][1], hg.pt[g][2], B, detJ)) continue;
                    fe += B.transpose() * plastic_stress(e, g, B * ue) *
                          (std::abs(detJ) * hg.w[g]);
                }
                scatter(8, fe.data());
            } else if (tet10) {
                std::array<Eigen::Vector3d, 10> ep;
                for (int j = 0; j < 10; ++j) ep[j] = node_pt(tn[j]);
                Eigen::Matrix<double, 30, 1> ue, fe;
                for (int j = 0; j < 10; ++j)
                    for (int k = 0; k < 3; ++k) ue(j * 3 + k) = u_full[tn[j] * 3 + k];
                fe.setZero();
                for (int g = 0; g < 4; ++g) {
                    Eigen::Matrix<double, 6, 30> B;
                    Eigen::Matrix<double, 10, 3> dNxyz;
                    double detJ;
                    if (!tet10_B_at(ep, gauss.pt[g][0], gauss.pt[g][1], gauss.pt[g][2], B,
                                    detJ, dNxyz))
                        continue;
                    fe += B.transpose() * plastic_stress(e, g, B * ue) *
                          (std::abs(detJ) * gauss.w[g]);
                }
                scatter(10, fe.data());
            } else {
                std::array<Eigen::Vector3d, 4> ep;
                for (int j = 0; j < 4; ++j) ep[j] = node_pt(tn[j]);
                Eigen::Matrix<double, 6, 12> B;
                double vol;
                if (!tet4_B(ep, B, vol)) continue;
                Eigen::Matrix<double, 12, 1> ue;
                for (int j = 0; j < 4; ++j)
                    for (int k = 0; k < 3; ++k) ue(j * 3 + k) = u_full[tn[j] * 3 + k];
                const Eigen::Matrix<double, 12, 1> fe =
                    B.transpose() * plastic_stress(e, 0, B * ue) * vol;
                scatter(4, fe.data());
            }
        }
        // Penalty ties carry load too: their internal force at a fixed DOF is part
        // of that support's reaction.
        for (const BondSpring& s : bond_springs) {
            if (s.a < 0 || s.a >= n_nodes || s.b < 0 || s.b >= n_nodes || s.a == s.b) continue;
            s.stiffness([&](int row, int i, int column, int j, double k) {
                const std::size_t at = static_cast<std::size_t>(row) * 3 + static_cast<std::size_t>(i);
                if (fixed_dof[at]) f_int[at] += k * u_full[static_cast<std::size_t>(column) * 3 + static_cast<std::size_t>(j)];
            });
        }
        for (const FeaBolt& b : bolts)
            for (std::size_t row = 0; row < b.rows.size(); ++row) {
                const double pull = b.stiffness(row) * b.stretch(u_full, static_cast<int>(row));
                const double more = res.large && res.large->solved ? b.stiffness(row) * b.stretch(res.large->more_mm, static_cast<int>(row)) : 0.0;
                for (std::size_t i = 0; i < b.nodes.size(); ++i)
                    for (std::size_t c = 0; c < 3; ++c) {
                        const std::size_t d = static_cast<std::size_t>(b.nodes[i]) * 3 + c;
                        if (!fixed_dof[d]) continue;
                        f_int[d] += pull * b.rows[row][i][c];
                        if (more != 0.0) res.large->held_force_n[d] += more * b.rows[row][i][c];
                    }
            }
        // Active contact pairs are load-carrying members: their internal force at a
        // fixed DOF belongs to that support's reaction exactly as a bond tie's does.
        // f_int(node) = weight·(k·g·n̂ + kt·(I-n̂n̂ᵀ)·du), with du the pair's opening and
        // g = gap0 + n̂·du — the constant gap0 term included, which is why the
        // support carries the load rather than the penalty offset.
        for (int p = 0; p < static_cast<int>(pairs.size()); ++p) {
            if (contact_active.empty() || !contact_active[static_cast<std::size_t>(p)])
                continue;
            const ContactPair& cp = pairs[static_cast<std::size_t>(p)];
            const auto du = pair_opening(cp, u_full);
            const double rel_n = along_normal(cp, du);
            const double gap = cp.gap0 + rel_n;
            for (int d = 0; d < 3; ++d) {
                const double tangential = frictional ? -cp.friction.force_n[static_cast<std::size_t>(d)]
                                                     : cp.kt * (du[d] - rel_n * cp.n[d]);
                const double force = cp.k * gap * cp.n[d] + tangential;
                for (const auto& [node, weight] : cp.opening) {
                    const std::size_t dof = static_cast<std::size_t>(node) * 3 + d;
                    if (fixed_dof[dof]) f_int[dof] += weight * force;
                }
            }
        }
        double reaction[3] = {0.0, 0.0, 0.0}, applied[3] = {0.0, 0.0, 0.0};
        double m_reaction[3] = {0.0, 0.0, 0.0}, m_applied[3] = {0.0, 0.0, 0.0};
        double load_scale = 0.0;
        auto add_moment = [](double* into, const double* r, const double* f) {
            into[0] += r[1] * f[2] - r[2] * f[1];
            into[1] += r[2] * f[0] - r[0] * f[2];
            into[2] += r[0] * f[1] - r[1] * f[0];
        };
        for (int i = 0; i < n_nodes; ++i) {
            const double* r = &points[static_cast<std::size_t>(i) * 3];
            double node_reaction[3], node_applied[3];
            for (int k = 0; k < 3; ++k) {
                const std::size_t d = static_cast<std::size_t>(i) * 3 + k;
                node_applied[k] = nodal_forces[d];
                node_reaction[k] = fixed_dof[d] ? f_int[d] - nodal_forces[d] : 0.0;
                if (fixed_dof[d]) res.held_dofs.push_back(static_cast<int>(d)), res.held_force.push_back(node_reaction[k]);
                reaction[k] += node_reaction[k];
                applied[k] += node_applied[k];
            }
            add_moment(m_reaction, r, node_reaction);
            add_moment(m_applied, r, node_applied);
            load_scale += std::hypot(node_applied[0], node_applied[1], node_applied[2]);
        }
        double imbalance2 = 0.0;
        for (int k = 0; k < 3; ++k) {
            res.reaction_force_n[static_cast<std::size_t>(k)] = reaction[k];
            res.applied_force_n[static_cast<std::size_t>(k)] = applied[k];
            res.reaction_moment_nmm[static_cast<std::size_t>(k)] = m_reaction[k];
            res.applied_moment_nmm[static_cast<std::size_t>(k)] = m_applied[k];
            const double sum = reaction[k] + applied[k];
            imbalance2 += sum * sum;
        }
        // A joint that is only tightened has no applied resultant to compare with.
        for (const FeaBolt& b : bolts) load_scale = std::max(load_scale, std::abs(b.preload_n));
        res.equilibrium_error_pct =
            std::sqrt(imbalance2) / std::max(load_scale, 1e-9) * 100.0;
        Eigen::Vector3d support = Eigen::Vector3d::Zero(), low, high;
        int supports = 0;
        for (int i = 0; i < n_nodes; ++i) {
            const Eigen::Vector3d p = Eigen::Map<const Eigen::Vector3d>(&points[static_cast<std::size_t>(i) * 3]);
            low = i == 0 ? p : Eigen::Vector3d(low.cwiseMin(p));
            high = i == 0 ? p : Eigen::Vector3d(high.cwiseMax(p));
            const std::size_t d = static_cast<std::size_t>(i) * 3;
            if (!fixed_dof[d] && !fixed_dof[d + 1] && !fixed_dof[d + 2]) continue;
            support += p;
            ++supports;
        }
        support /= std::max(supports, 1);
        const Eigen::Map<const Eigen::Vector3d> force(applied), moment(m_applied), held(m_reaction);
        const double size = (high - low).norm();
        // The last two keep rounding from counting as an error when nothing turns the part.
        const double scale = std::max({(moment - support.cross(force)).norm(),
                                       0.01 * force.norm() * size, 1e-6 * load_scale * size, 1e-9});
        res.moment_error_pct = (moment + held).norm() / scale * 100.0;
        prof.mark("reactions");
    }

    // ── Contact report: per-body-pair resultant, peak pressure, stabilizer share ──
    // Everything here is measured off the SAME iterate the displacements came from.
    // Compression is positive along n̂ (body A pushing body B away); the peak pressure
    // is the worst single pair's normal force over its own tributary node area, which is
    // a local contact pressure, not a resultant divided by a nominal patch.
    if (contact_mode && contact_report) {
        std::map<int, FeaContactGroup> by_group;
        struct Push {
            Eigen::Vector3d at;
            double force = 0.0, area = 0.0, h = 0.0;
            Eigen::Vector3d normal;
        };
        std::map<int, std::vector<Push>> pushes;
        double sum_normal = 0.0, sum_tangential = 0.0;
        int total_active = 0;
        TouchedNodes reached;
        for (std::size_t p = 0; p < pairs.size(); ++p) {
            const ContactPair& cp = pairs[p];
            auto it = by_group.find(cp.group);
            if (it == by_group.end()) {
                FeaContactGroup fresh;
                fresh.group = cp.group;
                it = by_group.emplace(cp.group, fresh).first;
            }
            FeaContactGroup& g = it->second;
            ++g.candidate_pairs;
            pushes[cp.group].push_back({cp.at, 0.0, cp.area, cp.h, Eigen::Vector3d(cp.n[0], cp.n[1], cp.n[2])});
            if (contact_active.empty() || !contact_active[p]) continue;
            const auto du = pair_opening(cp, u_full);
            const double rel_n = along_normal(cp, du);
            const double gap = cp.gap0 + rel_n;
            const double compression = -cp.k * gap;  // > 0 while pressed together
            ++g.active_pairs;
            ++total_active;
            reached.add(cp.a, cp.b, cp.opening);
            for (int d = 0; d < 3; ++d) g.force_n[static_cast<std::size_t>(d)] += compression * cp.n[d];
            double t2 = 0.0;
            for (int d = 0; d < 3; ++d) {
                const double t = cp.kt * (du[d] - rel_n * cp.n[d]);
                t2 += t * t;
            }
            sum_normal += std::abs(compression);
            sum_tangential += std::sqrt(t2);
            pushes[cp.group].back().force = compression;
            g.contact_area_mm2 += cp.area;
            g.max_penetration_mm = std::max(g.max_penetration_mm, -gap);
        }
        for (auto& [group, points_in] : pushes) {
            FeaContactGroup& g = by_group[group];
            // Points at the same x stay in order, so equal runs add up the same way.
            std::stable_sort(points_in.begin(), points_in.end(),
                             [](const Push& a, const Push& b) { return a.at(0) < b.at(0); });
            // The push at a single point carries the mesh's own ripple: average it, the nearer the more. At the rim of
            // a face all that lies to one side, where the pressure has fallen, so a slope is fitted along with it.
            // Wider than this reads a round peak lower, narrower lets the ripple through
            // (Hertz case in test_fea_verification.cpp).
            constexpr double kRadius = 0.75;  // of the element
            // The points less than `radius` from one, in their order. Cells of about that size hold them, so nobody reads through a whole strip.
            std::vector<double> lengths;
            for (const Push& at : points_in) lengths.push_back(at.h);
            std::nth_element(lengths.begin(), lengths.begin() + static_cast<std::ptrdiff_t>(lengths.size() / 2), lengths.end());
            constexpr double kWidest = 3.5;  // elements, of all readings below
            const double cell = std::max(kWidest * lengths[lengths.size() / 2], 1e-9 * (1.0 + points_in.back().at.norm()));
            using Cell = std::array<long long, 3>;
            const auto cell_of = [&](const Eigen::Vector3d& at) {
                return Cell{static_cast<long long>(std::floor(at(0) / cell)), static_cast<long long>(std::floor(at(1) / cell)),
                            static_cast<long long>(std::floor(at(2) / cell))};
            };
            std::map<Cell, std::vector<int>> cells;
            for (std::size_t i = 0; i < points_in.size(); ++i) cells[cell_of(points_in[i].at)].push_back(static_cast<int>(i));
            const auto near_to = [&](const Push& centre, double radius) {
                std::vector<int> found;
                const Eigen::Vector3d reach = Eigen::Vector3d::Constant(radius);
                const Cell low = cell_of(centre.at - reach), high = cell_of(centre.at + reach);
                for (long long x = low[0]; x <= high[0]; ++x)
                    for (long long y = low[1]; y <= high[1]; ++y)
                        for (auto it = cells.lower_bound({x, y, low[2]}); it != cells.end() && it->first <= Cell{x, y, high[2]}; ++it)
                            for (const int i : it->second)
                                if ((points_in[static_cast<std::size_t>(i)].at - centre.at).norm() < radius) found.push_back(i);
                std::sort(found.begin(), found.end());
                return found;
            };
            struct Reading {
                double fitted = 0.0, average = 0.0, one_sided = 0.0;  // the last: 0 inside a face, 1 at its rim
                double slope = 0.0;                                   // MPa per mm
            };
            const auto pressure = [&](const Push& centre, double radius, const std::vector<int>& around) -> Reading {
                if (!(radius > 0.0)) {  // hand-built springs carry no element size
                    const double at_point = centre.area > 0.0 ? centre.force / centre.area : 0.0;
                    return {at_point, at_point};
                }
                double force = 0.0, area = 0.0;
                Eigen::Vector3d force_at = Eigen::Vector3d::Zero(), area_at = Eigen::Vector3d::Zero();
                Eigen::Matrix3d spread = Eigen::Matrix3d::Zero();
                for (const int i : around) {
                    const Push* it = &points_in[static_cast<std::size_t>(i)];
                    Eigen::Vector3d away = (it->at - centre.at) / radius;
                    const double weight = 1.0 - away.norm();
                    if (weight <= 0.0) continue;
                    away -= away.dot(centre.normal) * centre.normal;
                    force += weight * it->force;
                    area += weight * it->area;
                    force_at += weight * it->force * away;
                    area_at += weight * it->area * away;
                    spread += weight * it->area * away * away.transpose();
                }
                if (!(area > 0.0)) return {};
                // Across a row of points there is no slope to find: this keeps it at zero there.
                spread += 1e-3 * area * Eigen::Matrix3d::Identity();
                const Eigen::Vector3d lean = spread.ldlt().solve(area_at);
                constexpr double kHalfDisc = 1.0 / M_PI;  // how far off its middle the weight of half a disc lies
                const double fitted = std::max(0.0, (force - lean.dot(force_at)) / (area - lean.dot(area_at)));
                return {fitted, force / area, std::min(1.0, area_at.norm() / area / kHalfDisc),
                        spread.ldlt().solve(force_at - fitted * area_at).norm() / radius};
            };
            // Ten-node elements carry a pressure that bends within a few of them, so a curved surface is fitted, over a zone
            // wide enough to even out the scatter from point to point. Straight fits read a ball on a block 3 % low, or the
            // rim of a bolt hole 1 to 2 % high by picking the highest of many scattered points.
            const auto curved = [&](const Push& centre, double radius, const std::vector<int>& around) -> std::optional<Reading> {
                const Eigen::Vector3d u = centre.normal.normalized().unitOrthogonal(), v = centre.normal.normalized().cross(u);
                using Terms = Eigen::Matrix<double, 6, 1>;  // 1, x, y, x^2, x y, y^2
                Eigen::Matrix<double, 6, 6> spread = Eigen::Matrix<double, 6, 6>::Zero();
                Terms force = Terms::Zero(), terms;
                double pressed = 0.0;
                for (const int i : around) {
                    const Push* it = &points_in[static_cast<std::size_t>(i)];
                    const Eigen::Vector3d away = (it->at - centre.at) / radius;
                    const double weight = 1.0 - away.norm();
                    if (weight <= 0.0) continue;
                    const double x = away.dot(u), y = away.dot(v);
                    terms << 1.0, x, y, x * x, x * y, y * y;
                    force += weight * it->force * terms;
                    spread += weight * it->area * terms * terms.transpose();
                    if (it->force > 0.0) pressed += weight * it->area;
                }
                // Where the parts leave each other the pressure stops short, which no such surface follows.
                if (pressed < 0.95 * spread(0, 0)) return std::nullopt;
                // As above: what the points cannot tell stays zero.
                spread.diagonal().tail<5>().array() += 1e-5 * spread(0, 0);
                const Terms fit = spread.ldlt().solve(force);
                return Reading{std::max(0.0, fit(0)), 0.0, pressure(centre, radius, around).one_sided, std::hypot(fit(1), fit(2)) / radius};
            };
            // Elsewhere, and in contacts of few elements, the slope serves. The points right at a rim stand for hardly any area
            // and scatter by several percent, so they get theirs from twice the width.
            const auto read = [&](const Push& at, const std::vector<int>& around) {
                if (tet10 && at.h > 0.0)
                    for (const double wide : {kWidest, 3.0, 2.5, 2.0, 1.5})  // elements
                        if (const auto found = curved(at, wide * at.h, around)) return *found;
                const Reading near_by = pressure(at, kRadius * at.h, around);
                return near_by.one_sided > 0.0 ? pressure(at, kRadius * (1.0 + near_by.one_sided) * at.h, around) : near_by;
            };
            std::vector<double> reads(points_in.size(), 0.0);
            const int n_points = static_cast<int>(points_in.size()), threads = fea_assembly_threads(n_points);
#pragma omp parallel for schedule(dynamic, 64) num_threads(threads) if (threads > 1)
            for (int i = 0; i < n_points; ++i) {
                const Push& at = points_in[static_cast<std::size_t>(i)];
                if (at.force > 0.0) reads[static_cast<std::size_t>(i)] = read(at, near_to(at, kWidest * at.h)).fitted;
            }
            const Push* top = nullptr;
            for (std::size_t i = 0; i < points_in.size(); ++i)
                if (reads[i] > g.max_contact_pressure_mpa) g.max_contact_pressure_mpa = reads[i], top = &points_in[i];
            // A round peak loses in proportion to the area averaged, so twice the area shows the loss. A rise towards a rim
            // the elements smooth away: bolted discs lacked what the pressure changes over up to 0.37 of an element.
            if (top) {
                constexpr double kSmoothed = 0.4;  // of the element
                const std::vector<int> around = near_to(*top, kWidest * top->h);
                const Reading close = pressure(*top, kRadius * top->h, around);
                const double fall = close.average - pressure(*top, kRadius * std::sqrt(2.0) * top->h, around).average;
                const double peak = g.max_contact_pressure_mpa, full = close.average + std::max(0.0, fall);
                const double round = full > 0.0 ? std::max(0.0, 1.0 - peak / full) : 0.0;
                const Reading at_top = read(*top, around);
                const double rising = kSmoothed * top->h * at_top.slope / peak;
                g.peak_pressure_loss = std::min(1.0, (1.0 - at_top.one_sided) * round + at_top.one_sided * rising);
            }
        }
        if (frictional) {
            std::map<int, std::vector<SlidePoint>> slide;
            for (const ContactPair& cp : pairs) {
                const ContactFriction& f = cp.friction;
                contact_report->friction.push_back(f);
                if (!(f.push_n > 0.0)) continue;
                FeaContactGroup& g = by_group[cp.group];
                for (std::size_t d = 0; d < 3; ++d) g.friction_force_n[d] += f.force_n[d];
                g.friction_limit_n += cp.mu * f.push_n;
                ++(f.slides || !(cp.mu > 0.0) ? g.sliding_pairs : g.sticking_pairs);
                g.max_slip_mm = std::max(g.max_slip_mm, f.slip_mm);
                slide[cp.group].push_back({cp.at, {cp.n[0], cp.n[1], cp.n[2]},
                                           Eigen::Vector3d::Map(f.force_n.data()), f.push_n, cp.mu * f.push_n});
            }
            for (const auto& [group, at] : slide) by_group[group].sliding_share = chudware::sim::sliding_share(at);
        }
        contact_report->groups.clear();
        contact_report->groups.reserve(by_group.size());
        for (auto& kv : by_group) {
            FeaContactGroup& g = kv.second;
            g.contact_force_n = std::sqrt(g.force_n[0] * g.force_n[0] +
                                          g.force_n[1] * g.force_n[1] +
                                          g.force_n[2] * g.force_n[2]);
            // On a strip narrower than an element the average above takes in points beside it that do
            // not touch.
            if (g.contact_area_mm2 > 0.0)
                g.max_contact_pressure_mpa =
                    std::max(g.max_contact_pressure_mpa, g.contact_force_n / g.contact_area_mm2);
            contact_report->groups.push_back(g);
        }
        contact_report->active_pairs = total_active;
        contact_report->active_nodes = reached.count();
        contact_report->tangential_force_fraction =
            sum_normal > 0.0 ? sum_tangential / sum_normal : 0.0;
    }
    if (cancelled()) return cancel_result();

    // Per-element stress -> node-averaged. The same pass accumulates von Mises and the
    // full symmetric stress tensor (sx,sy,sz,txy,tyz,txz) per node with the SAME
    // vm_count divisor, so every reported field comes from one consistent average.
    //
    // tet4 contributes ONE state to each of its nodes, because its stress really is
    // constant. tet10 and hex8 do NOT, and for tet10 that was a bug:
    // a quadratic element's stress varies over the element, so collapsing its 4 Gauss
    // points to a constant before the nodal average smooths the field twice and clips
    // every peak. Measured on the V&V plate-with-a-hole (Kirsch SCF 3.0, at h_eff
    // 3.45/2.87/2.59 mm): the element-constant form recovered SCF 1.47/1.76/2.44 where
    // CalculiX C3D10 on the IDENTICAL mesh and loads recovered 2.23/2.58/3.44 — tet10
    // read WORSE than tet4 at the concentration it exists to resolve, while the same
    // solve's far-field stress was right to 6e-4 and its displacements matched ccx to
    // 1e-7. So the 4 Gauss-point tensors are extrapolated to the corner nodes and each
    // mid-edge node takes the mean of its two corners — the C3D10 recovery, see
    // TET10_GP_AT_CORNER. hex8 is extrapolated for the same reason: its Gauss average
    // under-read the extreme-fibre stress of a bar 8 elements deep by 13 %
    // (test_fea_verification.cpp).
    std::vector<double> vm_accum(n_nodes, 0.0), vm_squares(n_nodes, 0.0);
    std::vector<std::uint8_t> between_materials(heterogeneous ? n_nodes : 0, 0);
    if (heterogeneous) {
        std::vector<int> own(n_nodes, -1);
        for (std::size_t k = 0; k < tets.size(); ++k) {
            const int material = materials.elem_material[k / static_cast<std::size_t>(nodes_per_elem)];
            int& first = own[static_cast<std::size_t>(tets[k])];
            if (first < 0) first = material;
            if (first != material) between_materials[static_cast<std::size_t>(tets[k])] = 1;
        }
    }
    std::vector<int> vm_count(n_nodes, 0);
    std::vector<double> sx_accum(n_nodes, 0.0), sy_accum(n_nodes, 0.0), sz_accum(n_nodes, 0.0);
    std::vector<double> txy_accum(n_nodes, 0.0), tyz_accum(n_nodes, 0.0), txz_accum(n_nodes, 0.0);
    res.element_von_mises.assign(n_tets, 0.0);
    res.element_factor_of_safety.assign(n_tets, 15.0);
    res.factor_of_safety.assign(n_nodes, 15.0);
    auto safety_factor = [](double yield, double vm) {
        return vm > 0.0 ? std::clamp(yield / vm, 0.0, 15.0) : 15.0;
    };
    // Recovery runs in CHUNKS: a chunk's element stresses are computed in PARALLEL into
    // a bounded buffer (~4 MB), then scattered SERIALLY in element order. The previous
    // shape materialized one ElemStress for every element in the mesh before scattering
    // any of them — on a 200k-element tet10 that is pure staging held next to the
    // factor, and it scaled with the mesh instead of being bounded. Scattering in
    // element order keeps the summation order (and hence the result) independent of the
    // host's core count.
    struct NodeStress { double vm, sx, sy, sz, txy, tyz, txz; };
    struct ElemStress { NodeStress n[10]; bool ok; };
    const int st_threads = fea_assembly_threads(n_tets);
    const int stress_chunk =
        std::max(1, static_cast<int>((4ull << 20) / sizeof(ElemStress)));
    std::vector<ElemStress> es(
        static_cast<std::size_t>(std::max(1, std::min(n_tets, stress_chunk))), ElemStress{});
    const HexGauss8 hg_stress;
    auto node_state = [](const Eigen::Matrix<double, 6, 1>& s) -> NodeStress {
        const double sx = s(0), sy = s(1), sz = s(2);
        const double txy = s(3), tyz = s(4), txz = s(5);
        const double vm = std::sqrt(0.5 * ((sx - sy) * (sx - sy) + (sy - sz) * (sy - sz) +
                                           (sz - sx) * (sz - sx) +
                                           6.0 * (txy * txy + tyz * tyz + txz * txz)));
        return NodeStress{vm, sx, sy, sz, txy, tyz, txz};
    };
    // Yield limit at a Gauss point, and the stress an extrapolated state may have under it. The solve
    // keeps the yield law at the Gauss points only: carried outward from there, a bent bar with a
    // 250 MPa limit read 318 at its surface. Mean stress is not limited by yielding and is kept. Where no
    // Gauss point yields, the stress is the elastic one and stays, so a surface past yield is seen.
    const bool any_yields = std::any_of(eq_plastic.begin(), eq_plastic.end(), [](double strain) { return strain > 0.0; });
    auto flow_limit = [&](int e, int g) {
        return eq_plastic.empty()
                   ? 0.0
                   : element_material(e).yield_mpa +
                         plastic_hardening *
                             eq_plastic[static_cast<std::size_t>(e) * plastic_ngp + g];
    };
    auto within_yield = [&](int e, Eigen::Matrix<double, 6, 1> s, double limit) {
        if (!any_yields) return s;
        limit = std::max(limit, element_material(e).yield_mpa);
        const double vm = node_state(s).vm;
        if (vm <= limit) return s;
        const double mean = s.head<3>().sum() / 3.0;
        s.head<3>().array() -= mean;
        s *= limit / vm;
        s.head<3>().array() += mean;
        return s;
    };
    // One element's recovered stress AT EACH OF ITS NODES, for whichever order this
    // mesh carries.
    auto elem_stress = [&](int e, const std::vector<double>& u, bool large = false) -> ElemStress {
        ElemStress out{};
        if (hex8) {
            std::array<Eigen::Vector3d, 8> ep;
            std::array<int, 8> tn;
            for (int j = 0; j < 8; ++j) { tn[j] = tets[e * 8 + j]; ep[j] = node_pt(tn[j]); }
            Eigen::Matrix<double, 24, 1> ue;
            for (int j = 0; j < 8; ++j)
                for (int k = 0; k < 3; ++k) ue(j * 3 + k) = u[tn[j] * 3 + k];
            Eigen::Matrix<double, 6, 8> gp;
            for (int g = 0; g < 8; ++g) {
                Eigen::Matrix<double, 6, 24> B;
                double detJ;
                if (!hex8_B_at(ep, hg_stress.pt[g][0], hg_stress.pt[g][1], hg_stress.pt[g][2],
                               B, detJ))
                    return out;
                gp.col(g) = plastic_stress(e, g, B * ue);
            }
            // Trilinear extrapolation of the 2x2x2 points to the corners, which sit at
            // sqrt(3) in the coordinates where those points are at +-1.
            for (int j = 0; j < 8; ++j) {
                Eigen::Matrix<double, 6, 1> corner = Eigen::Matrix<double, 6, 1>::Zero();
                double limit = 0.0;
                for (int g = 0; g < 8; ++g) {
                    double w = 1.0;
                    for (int k = 0; k < 3; ++k)
                        w *= 0.5 * (1.0 + std::sqrt(3.0) * HEX_NAT[j][k] * HEX_NAT[g][k]);
                    corner += w * gp.col(g);
                    limit += w * flow_limit(e, g);
                }
                out.n[j] = node_state(within_yield(e, corner, limit));
            }
        } else if (tet10) {
            std::array<Eigen::Vector3d, 10> ep;
            std::array<int, 10> tn;
            for (int j = 0; j < 10; ++j) { tn[j] = tets[e * 10 + j]; ep[j] = node_pt(tn[j]); }
            Eigen::Matrix<double, 30, 1> ue;
            for (int j = 0; j < 10; ++j)
                for (int k = 0; k < 3; ++k) ue(j * 3 + k) = u[tn[j] * 3 + k];
            Eigen::Matrix<double, 6, 4> gp = Eigen::Matrix<double, 6, 4>::Zero();
            int ngp = 0;
            for (int g = 0; g < 4; ++g) {
                Eigen::Matrix<double, 6, 30> B;
                double detJ;
                Eigen::Matrix<double, 10, 3> dNxyz;
                if (!tet10_B_at(ep, gauss.pt[g][0], gauss.pt[g][1], gauss.pt[g][2], B, detJ,
                                dNxyz))
                    continue;
                Eigen::Matrix<double, 6, 1> strain = B * ue;
                if (large) {  // the stretch that comes with the square of the movement
                    const Eigen::Matrix3d slope = Eigen::Map<const Eigen::Matrix<double, 3, 10>>(ue.data()) * dNxyz;
                    const Eigen::Matrix3d square = 0.5 * slope.transpose() * slope;
                    strain.head<3>() += square.diagonal();
                    strain.tail<3>() += 2.0 * Eigen::Vector3d(square(0, 1), square(1, 2), square(0, 2));
                }
                gp.col(ngp++) = plastic_stress(e, g, strain);
            }
            if (ngp == 4) {
                const Eigen::Matrix<double, 6, 1> gsum = gp.rowwise().sum();
                Eigen::Matrix<double, 6, 4> cn;
                for (int i = 0; i < 4; ++i)
                    cn.col(i) = TET10_EXTRAP_SCALE *
                                (gp.col(TET10_GP_AT_CORNER[i]) - TET10_EXTRAP_B * gsum);
                if (!eq_plastic.empty()) {
                    const double sum =
                        flow_limit(e, 0) + flow_limit(e, 1) + flow_limit(e, 2) + flow_limit(e, 3);
                    for (int i = 0; i < 4; ++i)
                        cn.col(i) = within_yield(
                            e, cn.col(i),
                            TET10_EXTRAP_SCALE *
                                (flow_limit(e, TET10_GP_AT_CORNER[i]) - TET10_EXTRAP_B * sum));
                }
                for (int i = 0; i < 4; ++i) out.n[i] = node_state(cn.col(i));
                for (int m = 0; m < 6; ++m)
                    out.n[4 + m] = node_state(
                        0.5 * (cn.col(TET10_MID_EDGE[m][0]) + cn.col(TET10_MID_EDGE[m][1])));
            } else if (ngp > 0) {
                // A degenerate Gauss point leaves the extrapolation ill-posed (the map
                // needs all four): fall back to the mean of the points that did
                // evaluate, element-constant, rather than dropping the element.
                const NodeStress st = node_state(gp.leftCols(ngp).rowwise().sum() /
                                                 static_cast<double>(ngp));
                for (int j = 0; j < 10; ++j) out.n[j] = st;
            } else {
                return out;
            }
        } else {
            std::array<Eigen::Vector3d, 4> ep;
            std::array<int, 4> tn;
            for (int j = 0; j < 4; ++j) { tn[j] = tets[e * 4 + j]; ep[j] = node_pt(tn[j]); }
            Eigen::Matrix<double, 6, 12> B;
            double vol;
            if (!tet4_B(ep, B, vol)) return out;
            Eigen::Matrix<double, 12, 1> ue;
            for (int j = 0; j < 4; ++j)
                for (int k = 0; k < 3; ++k) ue(j * 3 + k) = u[tn[j] * 3 + k];
            const NodeStress st = node_state(plastic_stress(e, 0, B * ue));
            for (int j = 0; j < 4; ++j) out.n[j] = st;
        }
        out.ok = true;
        return out;
    };
    const auto take_heat_off = [&](int e, ElemStress& s) {
        if (held_heat.empty()) return;
        // Equal in all directions, so it changes neither the von Mises stress nor what yields.
        const double* held = &held_heat[4 * static_cast<std::size_t>(e)];
        for (int j = 0; j < stride; ++j) {
            const double p = tet10 ? (j < 4 ? held[j] : 0.5 * (held[TET10_MID_EDGE[j - 4][0]] + held[TET10_MID_EDGE[j - 4][1]]))
                                   : 0.25 * (held[0] + held[1] + held[2] + held[3]);
            s.n[j].sx -= p;
            s.n[j].sy -= p;
            s.n[j].sz -= p;
        }
    };
    for (int c0 = 0; c0 < n_tets; c0 += stress_chunk) {
        const int c1 = std::min(n_tets, c0 + stress_chunk);
#if defined(CHUDWARE_HAVE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(st_threads) if (st_threads > 1)
#endif
        for (int e = c0; e < c1; ++e)
            es[static_cast<std::size_t>(e - c0)] = elem_stress(e, u_full);
        for (int e = c0; e < c1; ++e) {
            ElemStress& s = es[static_cast<std::size_t>(e - c0)];
            if (!s.ok) {
                res.error = "fea_static: stress recovery failed for an element";
                return res;
            }
            take_heat_off(e, s);
            for (int j = 0; j < stride; ++j) {
                const NodeStress& v = s.n[j];
                if (!std::isfinite(v.vm) || !std::isfinite(v.sx) || !std::isfinite(v.sy) ||
                    !std::isfinite(v.sz) || !std::isfinite(v.txy) ||
                    !std::isfinite(v.tyz) || !std::isfinite(v.txz)) {
                    res.error = "fea_static: stress recovery failed for an element";
                    return res;
                }
                const int nid = tets[static_cast<std::size_t>(e) * stride + j];
                res.element_von_mises[e] = std::max(res.element_von_mises[e], v.vm);
                vm_accum[nid] += v.vm; vm_count[nid] += 1;
                vm_squares[nid] += v.vm * v.vm;
                sx_accum[nid] += v.sx;  sy_accum[nid] += v.sy;  sz_accum[nid] += v.sz;
                txy_accum[nid] += v.txy; tyz_accum[nid] += v.tyz; txz_accum[nid] += v.txz;
            }
            const double fos = element_material(e).directional ? 15.0 : safety_factor(element_material(e).yield_mpa, res.element_von_mises[e]);
            res.element_factor_of_safety[e] = fos;
            if (heterogeneous)
                for (int j = 0; j < stride; ++j) {
                    const int nid = tets[static_cast<std::size_t>(e) * stride + j];
                    res.factor_of_safety[nid] = std::min(res.factor_of_safety[nid], fos);
                }
        }
        if (cancelled()) return cancel_result();
    }
    res.von_mises.assign(n_nodes, 0.0);
    for (int i = 0; i < n_nodes; ++i)
        if (vm_count[i] > 0) res.von_mises[i] = vm_accum[i] / vm_count[i];
    // Gives the stress that the movement `u` makes in each element at each of its nodes to `add`.
    const auto stress_of = [&](const std::vector<double>& u, const auto& add, bool large = false) {
        for (int c0 = 0; c0 < n_tets && !cancelled(); c0 += stress_chunk) {
            const int c1 = std::min(n_tets, c0 + stress_chunk);
#if defined(CHUDWARE_HAVE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(st_threads) if (st_threads > 1)
#endif
            for (int e = c0; e < c1; ++e)
                es[static_cast<std::size_t>(e - c0)] = elem_stress(e, u, large);
            for (int e = c0; large && e < c1; ++e) take_heat_off(e, es[static_cast<std::size_t>(e - c0)]);
            for (int e = c0; e < c1; ++e)
                for (int j = 0; j < stride; ++j)
                    add(tets[static_cast<std::size_t>(e) * stride + j], es[static_cast<std::size_t>(e - c0)].n[j]);
        }
    };
    if (res.large && res.large->solved && !any_yields) {
        std::vector<double> moved = u_full;
        for (std::size_t i = 0; i < moved.size(); ++i) moved[i] += res.large->more_mm[i];
        auto& real = res.large_stress.emplace();
        real.von_mises.assign(n_nodes, 0.0), real.factor_of_safety.assign(n_nodes, 15.0);
        for (auto& part : real.stress) part.assign(n_nodes, 0.0);
        // As above: with several materials the highest stress of an element counts against its own strength.
        std::vector<double> highest(heterogeneous ? n_tets : 0, 0.0);
        std::size_t at = 0;
        stress_of(moved, [&](int node, const NodeStress& s) {
            const double parts[] = {s.sx, s.sy, s.sz, s.txy, s.tyz, s.txz};
            for (std::size_t k = 0; k < 6; ++k) real.stress[k][node] += parts[k] / vm_count[node];
            real.von_mises[node] += s.vm / vm_count[node];
            if (heterogeneous) highest[at / stride] = std::max(highest[at / stride], s.vm), ++at;
        }, true);
        if (cancelled()) return cancel_result();
        for (int i = 0; i < n_nodes && !heterogeneous; ++i) real.factor_of_safety[i] = safety_factor(elastic[0].yield_mpa, real.von_mises[i]);
        for (std::size_t k = 0; k < tets.size() && heterogeneous; ++k) {
            const auto& own = element_material(static_cast<int>(k / stride));
            double& lowest = real.factor_of_safety[static_cast<std::size_t>(tets[k])];
            if (!own.directional) lowest = std::min(lowest, safety_factor(own.yield_mpa, highest[k / stride]));
        }
    }
    for (const std::vector<double>& from : contact_options.change_from) {
        std::vector<double> moved(u_full.size()), change(n_nodes, 0.0);
        for (std::size_t i = 0; i < moved.size(); ++i) moved[i] = u_full[i] - from[i];
        stress_of(moved, [&](int node, const NodeStress& s) { change[node] += s.vm / vm_count[node]; });
        res.von_mises_change.push_back(std::move(change));
    }
    for (const auto& [movement, stress] : {std::pair{&movement_rate, &res.stress_rate},
                                           std::pair{&movement_rate_start, &res.stress_rate_start}}) {
        if (movement->empty()) continue;
        for (auto& part : *stress) part.assign(n_nodes, 0.0);
        stress_of(*movement, [&, into = stress](int node, const NodeStress& s) {
            const double parts[] = {s.sx, s.sy, s.sz, s.txy, s.tyz, s.txz};
            for (std::size_t k = 0; k < 6; ++k) (*into)[k][node] += parts[k] / vm_count[node];
        });
    }
    if (cancelled()) return cancel_result();
    if (!heterogeneous)
        for (int i = 0; i < n_nodes; ++i)
            res.factor_of_safety[i] = safety_factor(elastic[0].yield_mpa, res.von_mises[i]);

    // ── Additive principal/shear/normal-component recovery ───────────────────
    // Average each tensor component (same divisor), build the 3x3 symmetric stress
    // tensor per node, and take its eigenvalues (ascending: p3=eig[0], p1=eig[2]).
    res.principal1.assign(n_nodes, 0.0);
    res.principal3.assign(n_nodes, 0.0);
    res.max_shear.assign(n_nodes, 0.0);
    res.stress_scatter.assign(n_nodes, 0.0);
    res.stress_xx.assign(n_nodes, 0.0);
    res.stress_yy.assign(n_nodes, 0.0);
    res.stress_zz.assign(n_nodes, 0.0);
    res.stress_xy.assign(n_nodes, 0.0);
    res.stress_yz.assign(n_nodes, 0.0);
    res.stress_xz.assign(n_nodes, 0.0);
    Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> eig_solver;
    for (int i = 0; i < n_nodes; ++i) {
        if (vm_count[i] <= 0) continue;  // no incident elements -> leave zeros
        const double inv = 1.0 / static_cast<double>(vm_count[i]);
        const double sx = sx_accum[i] * inv;
        const double sy = sy_accum[i] * inv;
        const double sz = sz_accum[i] * inv;
        const double txy = txy_accum[i] * inv;
        const double tyz = tyz_accum[i] * inv;
        const double txz = txz_accum[i] * inv;
        res.stress_xx[i] = sx;
        res.stress_yy[i] = sy;
        res.stress_zz[i] = sz;
        res.stress_xy[i] = txy;
        res.stress_yz[i] = tyz;
        res.stress_xz[i] = txz;
        Eigen::Matrix3d T;
        T << sx, txy, txz,
             txy, sy, tyz,
             txz, tyz, sz;
        if (!T.allFinite()) continue;  // guard NaN/inf -> leave zeros
        // The square of the von Mises stress is a quadratic form, so mean of the squares less square of the mean.
        const double apart = 0.5 * ((sx - sy) * (sx - sy) + (sy - sz) * (sy - sz) + (sz - sx) * (sz - sx)) +
                             3.0 * (txy * txy + tyz * tyz + txz * txz);
        res.stress_scatter[i] = std::sqrt(std::max(0.0, vm_squares[i] * inv - apart));
        if (heterogeneous && between_materials[i]) res.stress_scatter[i] = std::numeric_limits<double>::quiet_NaN();
        eig_solver.computeDirect(T);
        if (eig_solver.info() != Eigen::Success) continue;
        const Eigen::Vector3d ev = eig_solver.eigenvalues();  // ascending
        const double p3 = ev(0), p1 = ev(2);
        if (!std::isfinite(p1) || !std::isfinite(p3)) continue;
        res.principal1[i] = p1;
        res.principal3[i] = p3;
        res.max_shear[i] = (p1 - p3) * 0.5;
    }

    // Stress immediately adjacent to an ideal fully-fixed boundary is a
    // discretization singularity: its peak depends on Poisson ratio and mesh
    // orientation and does not converge to a material-comparable design value.
    // Keep the full nodal fields, but report extrema from nodes outside the
    // two-element fixture patch. If the fixture consumes the whole mesh, fall
    // back to the complete field rather than fabricating a zero-stress result.
    std::vector<char> summary_node(static_cast<size_t>(n_nodes), 1);
    if (!fixed_nodes.empty() || !contact_options.weld_nodes.empty()) {
        std::vector<char> excluded(static_cast<size_t>(n_nodes), 0);
        for (int node : fixed_nodes) excluded[static_cast<size_t>(node)] = 1;
        // Two element rings put the reported peak beyond the ideal clamp's
        // Poisson-sensitive boundary layer while retaining the full field for
        // callers that explicitly inspect the fixture neighbourhood.
        for (int ring = 0; ring < 2; ++ring) {
            std::vector<char> expanded = excluded;
            for (int e = 0; e < n_tets; ++e) {
                const int* element = &tets[static_cast<size_t>(e) * stride];
                bool touches_excluded = false;
                for (int j = 0; j < stride; ++j)
                    touches_excluded = touches_excluded ||
                                       excluded[static_cast<size_t>(element[j])];
                if (touches_excluded)
                    for (int j = 0; j < stride; ++j)
                        expanded[static_cast<size_t>(element[j])] = 1;
            }
            excluded.swap(expanded);
        }
        for (int node : contact_options.weld_nodes) excluded[static_cast<size_t>(node)] = 1;
        for (int i = 0; i < n_nodes; ++i)
            summary_node[static_cast<size_t>(i)] =
                !excluded[static_cast<size_t>(i)];
        if (std::none_of(summary_node.begin(), summary_node.end(),
                         [](char selected) { return selected != 0; }))
            std::fill(summary_node.begin(), summary_node.end(), 1);
    }
    // One number says nothing about a material that is stronger in some directions. Beside another one it does not count.
    std::vector<std::uint8_t>& unjudged = res.unjudged;
    if (std::any_of(elastic.begin(), elastic.end(), [](const auto& m) { return m.directional; })) {
        unjudged.assign(static_cast<size_t>(n_nodes), 0);
        for (int e = 0; e < n_tets; ++e)
            if (element_material(e).directional)
                for (int j = 0; j < stride; ++j) unjudged[static_cast<size_t>(tets[static_cast<size_t>(e) * stride + j])] = 1;
        bool other = false;
        for (int node : tets) other = other || !unjudged[static_cast<size_t>(node)];
        if (!other) unjudged.clear();
        for (size_t i = 0; i < unjudged.size(); ++i)
            if (unjudged[i]) summary_node[i] = 0;
    }
    // Summary (trusted max von Mises, global max displacement, factor of safety).
    double max_vm = 0.0, max_disp = 0.0;
    for (int i = 0; i < n_nodes; ++i)
        if (summary_node[static_cast<size_t>(i)])
            max_vm = std::max(max_vm, res.von_mises[static_cast<size_t>(i)]);
    for (double v : res.disp_magnitude) max_disp = std::max(max_disp, v);
    double min_fos = 15.0;
    if (heterogeneous) {
        for (int e = 0; e < n_tets; ++e) {
            bool selected = false;
            for (int j = 0; j < stride; ++j)
                selected = selected ||
                           summary_node[tets[static_cast<std::size_t>(e) * stride + j]];
            if (selected) min_fos = std::min(min_fos, res.element_factor_of_safety[e]);
        }
    } else {
        for (int i = 0; i < n_nodes; ++i)
            if (summary_node[static_cast<std::size_t>(i)])
                min_fos = std::min(min_fos, res.factor_of_safety[i]);
    }

    res.max_von_mises_mpa = max_vm;
    res.max_disp_mm = max_disp;
    res.min_fos = min_fos;

    // Export the exclusion as data, not as a footnote: the mask that produced
    // max_von_mises_mpa/min_fos, the count it dropped, and the SAME reduction
    // with no mask. Whoever reads the nodal field (a .vtu, ParaView, a script)
    // sees a peak the summary does not report, and the only honest way to close
    // that gap is to ship the mask beside the field and the raw number beside
    // the reported one. Additive: nothing above is recomputed or altered.
    res.summary_node.assign(static_cast<size_t>(n_nodes), 1);
    res.summary_excluded_nodes = 0;
    for (int i = 0; i < n_nodes; ++i) {
        const bool selected = summary_node[static_cast<size_t>(i)] != 0;
        res.summary_node[static_cast<size_t>(i)] = selected ? uint8_t{1} : uint8_t{0};
        if (!selected && (unjudged.empty() || !unjudged[static_cast<size_t>(i)])) ++res.summary_excluded_nodes;
    }
    double max_vm_raw = 0.0;
    int max_vm_raw_node = -1;
    for (int i = 0; i < n_nodes; ++i) {
        const double v = res.von_mises[static_cast<size_t>(i)];
        if (!unjudged.empty() && unjudged[static_cast<size_t>(i)]) continue;
        if (max_vm_raw_node < 0 || v > max_vm_raw) {
            max_vm_raw = v;
            max_vm_raw_node = i;
        }
    }
    double min_fos_raw = 15.0;
    for (double fos : heterogeneous ? res.element_factor_of_safety : res.factor_of_safety)
        min_fos_raw = std::min(min_fos_raw, fos);
    res.max_von_mises_raw_mpa = max_vm_raw;
    res.min_fos_raw = std::min(std::max(min_fos_raw, 0.0), 15.0);
    res.max_von_mises_raw_node = max_vm_raw_node;

    // Additive summary extrema over the per-node principal/shear arrays.
    double max_p1 = 0.0, min_p3 = 0.0, max_sh = 0.0;
    bool first_p1 = true, first_p3 = true;
    for (int i = 0; i < n_nodes; ++i) {
        if (vm_count[i] <= 0) continue;
        if (!summary_node[static_cast<size_t>(i)]) continue;
        const double p1 = res.principal1[i], p3 = res.principal3[i], sh = res.max_shear[i];
        if (first_p1 || p1 > max_p1) { max_p1 = p1; first_p1 = false; }
        if (first_p3 || p3 < min_p3) { min_p3 = p3; first_p3 = false; }
        if (sh > max_sh) max_sh = sh;
    }
    res.max_principal_mpa = first_p1 ? 0.0 : max_p1;
    res.min_principal_mpa = first_p3 ? 0.0 : min_p3;
    res.max_shear_mpa = max_sh;
    res.n_nodes = n_nodes;
    res.n_elems = n_tets;
    res.ok = true;
    prof.mark("stress-recovery");
    return res;
}

FeaStaticResult fea_static_solve(const std::vector<double>& points, const std::vector<int>& tets,
                                 double E_mpa, double nu, double yield_mpa,
                                 const std::vector<int>& fixed_nodes,
                                 const std::vector<double>& nodal_forces, int nodes_per_elem,
                                 const std::vector<BondSpring>& bond_springs,
                                 const SimCancelToken& cancel_token,
                                 const FeaMaterials& materials,
                                 const std::vector<int>& roller_dofs, const SteadyLoad* pressed) {
    return solve_impl(points, tets, E_mpa, nu, yield_mpa, fixed_nodes, nodal_forces,
                      nodes_per_elem, bond_springs, {}, FeaContactOptions{}, nullptr,
                      nullptr, nullptr, cancel_token, materials, roller_dofs, {}, pressed);
}

void append_couplings(const ContactSpring& spring, std::vector<std::array<int, 2>>& out) {
    if (spring.opening.empty()) out.push_back({spring.a, spring.b});
    for (std::size_t i = 0; i < spring.opening.size(); ++i)
        for (std::size_t j = i + 1; j < spring.opening.size(); ++j)
            out.push_back({spring.opening[i].first, spring.opening[j].first});
}

FeaStaticResult fea_static_solve_contact(
    const std::vector<double>& points, const std::vector<int>& tets, double E_mpa,
    double nu, double yield_mpa, const std::vector<int>& fixed_nodes,
    const std::vector<double>& nodal_forces, int nodes_per_elem,
    const std::vector<BondSpring>& bond_springs,
    const std::vector<ContactSpring>& contact_springs, const FeaContactOptions& options,
    FeaContactReport& report, const SimCancelToken& cancel_token,
    const FeaMaterials& materials, const std::vector<FeaBolt>& bolts,
    const std::vector<int>& roller_dofs) {
    report = FeaContactReport{};
    if (contact_springs.empty()) {
        FeaStaticResult res;
        res.n_dof = static_cast<int>(points.size());
        res.error =
            "fea_static: contact study has no candidate contact pairs — nothing to "
            "solve unilaterally. Raise max_gap_mm, or run the static study instead.";
        return res;
    }
    // The constant part of a bolt's pull is a load like any other; its forces cancel, so the
    // applied resultant the result reports is still the study's own.
    std::vector<double> forces = nodal_forces;
    add_bolt_pull(bolts, 1.0, forces);
    return solve_impl(points, tets, E_mpa, nu, yield_mpa, fixed_nodes, forces,
                      nodes_per_elem, bond_springs, contact_springs, options, &report,
                      nullptr, nullptr, cancel_token, materials, roller_dofs, bolts);
}

FeaStaticResult fea_static_solve_plastic(
    const std::vector<double>& points, const std::vector<int>& tets, double E_mpa,
    double nu, double yield_mpa, const std::vector<int>& fixed_nodes,
    const std::vector<double>& nodal_forces, int nodes_per_elem,
    const std::vector<BondSpring>& bond_springs,
    const std::vector<ContactSpring>& contact_springs, const FeaContactOptions& options,
    const FeaPlasticity& plasticity, FeaContactReport& contact_report,
    FeaPlasticReport& plastic_report, const SimCancelToken& cancel_token,
    const FeaMaterials& materials, const std::vector<int>& roller_dofs) {
    contact_report = FeaContactReport{};
    plastic_report = FeaPlasticReport{};
    if (!plasticity.enabled) {
        FeaStaticResult res;
        res.n_dof = static_cast<int>(points.size());
        res.error =
            "fea_static: fea_static_solve_plastic was called with plasticity disabled — "
            "use fea_static_solve or fea_static_solve_contact for the linear-elastic "
            "law.";
        return res;
    }
    return solve_impl(points, tets, E_mpa, nu, yield_mpa, fixed_nodes, nodal_forces,
                      nodes_per_elem, bond_springs, contact_springs, options,
                      &contact_report, &plasticity, &plastic_report, cancel_token, materials,
                      roller_dofs);
}

}  // namespace chudware::sim
