// Supernodal multifrontal sparse Cholesky — see supernodal_llt.h.
//
// analyze():  fill-reducing ordering (AMD on the node graph) -> elimination tree ->
//             postorder -> column counts -> supernodes (with relaxed amalgamation) ->
//             row structures -> a scatter map from A's values into the supernodes.
// factorize(): one dense frontal matrix per supernode, eliminated leaves-first. A
//             front is the supernode's own columns (stored in the factor) plus the
//             update it passes to its parent.
//
// A displacement stiffness is made of full 3x3 node blocks, so its three columns per
// node share one structure. The symbolic phase runs on the node graph in that case:
// a ninth of the pattern, and the ordering cannot split a node.

#include "sim/supernodal_llt.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <new>

#include <Eigen/Dense>
#include <Eigen/OrderingMethods>

#ifdef CHUDWARE_HAVE_OPENMP
#include <omp.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
#define CHUDWARE_SUPERNODAL_X64 1
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#define CHUDWARE_AVX2_FN
#else
#define CHUDWARE_AVX2_FN __attribute__((target("avx2,fma")))
#endif
#endif

namespace chudware::sim {
namespace {

// Pivot panel width and trailing-update column chunk. Both are fixed so the
// arithmetic — and therefore the result — is the same on any thread count.
constexpr int kPanel = 96;
constexpr int kChunk = 96;
constexpr int kSolveRows = 512;
// The panel's triangular solve runs in sub-blocks this wide, so that all but a
// kSolveBlock/kPanel share of it is a matrix product.
constexpr int kSolveBlock = 24;
// A front costing more than this (k * f^2) is eliminated on its own with threaded
// dense kernels; cheaper fronts are eliminated side by side, one thread each.
constexpr double kBigFrontWork = 5e7;
// Entries of a block from which a solve shares it between the threads, and of a factor from which it uses any.
constexpr std::int64_t kBigBlock = 200000, kSerialSolve = 1000000;
// Nested dissection is tried from this many graph nodes, and stops splitting below
// the leaf size.
constexpr int kDissectionMinNodes = 2000;
constexpr int kDissectionLeaf = 96;
// How often a matrix with `changing` unknowns is factored, for choosing its ordering.
constexpr int kSolvesExpected = 6;
// Multiplications that take as long as handing one entry of an update to the next front (measured).
constexpr double kCopyWork = 100.0;

using DMap = Eigen::Map<Eigen::MatrixXd, 0, Eigen::OuterStride<>>;
using CMap = Eigen::Map<const Eigen::MatrixXd, 0, Eigen::OuterStride<>>;

bool columns_sorted(int n, const int* ap, const int* ai) {
    for (int c = 0; c < n; ++c)
        for (int p = ap[c] + 1; p < ap[c + 1]; ++p)
            if (ai[p] <= ai[p - 1]) return false;
    return true;
}

// True when the lower triangle is made of complete 3x3 blocks on a node grid of
// three consecutive unknowns: the three columns of a node carry the same rows.
bool has_triple_blocks(int n, const int* ap, const int* ai) {
    if (n == 0 || n % 3 != 0) return false;
    for (int c0 = 0; c0 < n; c0 += 3) {
        int tail[3];
        for (int j = 0; j < 3; ++j) {
            const int col = c0 + j;
            const int end = ap[col + 1];
            int p = static_cast<int>(std::lower_bound(ai + ap[col], ai + end, col) - ai);
            for (int r = col; r < c0 + 3; ++r, ++p)
                if (p >= end || ai[p] != r) return false;
            tail[j] = p;
        }
        const int len = ap[c0 + 1] - tail[0];
        if (len % 3 != 0 || ap[c0 + 2] - tail[1] != len || ap[c0 + 3] - tail[2] != len)
            return false;
        for (int q = 0; q < len; q += 3) {
            const int r = ai[tail[0] + q];
            if (r % 3 != 0 || ai[tail[0] + q + 1] != r + 1 || ai[tail[0] + q + 2] != r + 2)
                return false;
        }
        if (len > 0 &&
            (std::memcmp(ai + tail[0], ai + tail[1], sizeof(int) * len) != 0 ||
             std::memcmp(ai + tail[0], ai + tail[2], sizeof(int) * len) != 0))
            return false;
    }
    return true;
}

// Strict-lower graph of the nodes that hold b = 3 consecutive unknowns each, as lists of the later nodes (gp, gi), when
// the lower triangle is made of 3x3 blocks on them or nearly so. A spring that acts along one direction joins two
// nodes by a part of a block, and what is missing there counts as zero. Else the graph of the unknowns, with b = 1.
// 0 when it is too large.
int node_graph(int n, const int* ap, const int* ai, std::vector<int>& gp, std::vector<int>& gi) {
    for (const int b : {3, 1}) {
        if (n % b != 0) continue;
        const int nn = n / b;
        std::vector<int> seen(static_cast<std::size_t>(nn), -1);
        int64_t stored = 0;
        gp.assign(static_cast<std::size_t>(nn) + 1, 0);
        gi.clear();
        for (int node = 0; node < nn; ++node) {
            const auto first = gi.size();
            for (int c = node * b; c < (node + 1) * b; ++c) {
                const int* from = std::lower_bound(ai + ap[c], ai + ap[c + 1], c);
                stored += ai + ap[c + 1] - from;
                for (; from != ai + ap[c + 1]; ++from) {
                    const int row = *from / b;
                    if (row == node || seen[static_cast<std::size_t>(row)] == node) continue;
                    seen[static_cast<std::size_t>(row)] = node;
                    gi.push_back(row);
                }
            }
            if (gi.size() > 2000000000ull) return 0;
            std::sort(gi.begin() + static_cast<std::ptrdiff_t>(first), gi.end());
            gp[static_cast<std::size_t>(node) + 1] = static_cast<int>(gi.size());
        }
        const double whole = static_cast<double>(b) * b * static_cast<double>(gi.size()) + 0.5 * b * (b + 1.0) * nn;
        if (b == 1 || whole <= 1.2 * static_cast<double>(stored)) return b;
    }
    return 0;
}

// Strict-lower node graph (g) renumbered by `inv`, as per-node lists keyed by the
// larger (`by_high`) or the smaller endpoint, holding the other endpoint.
void renumbered_lists(int nn, const std::vector<int>& gp, const std::vector<int>& gi,
                      const std::vector<int>& inv, bool by_high, std::vector<int>& lp,
                      std::vector<int>& li) {
    lp.assign(static_cast<std::size_t>(nn) + 1, 0);
    for (int c = 0; c < nn; ++c)
        for (int p = gp[c]; p < gp[c + 1]; ++p) {
            const int a = inv[c], b = inv[gi[p]];
            ++lp[static_cast<std::size_t>(by_high ? std::max(a, b) : std::min(a, b)) + 1];
        }
    for (int j = 0; j < nn; ++j) lp[j + 1] += lp[j];
    li.resize(static_cast<std::size_t>(lp[nn]));
    std::vector<int> cur(lp.begin(), lp.end() - 1);
    for (int c = 0; c < nn; ++c)
        for (int p = gp[c]; p < gp[c + 1]; ++p) {
            const int a = inv[c], b = inv[gi[p]];
            const int lo = std::min(a, b), hi = std::max(a, b);
            li[cur[by_high ? hi : lo]++] = by_high ? lo : hi;
        }
}

// Liu's elimination tree with path compression. up = rows above the diagonal.
void elimination_tree(int nn, const std::vector<int>& up_p, const std::vector<int>& up_i,
                      std::vector<int>& parent) {
    parent.assign(nn, -1);
    std::vector<int> ancestor(nn, -1);
    for (int j = 0; j < nn; ++j)
        for (int p = up_p[j]; p < up_p[j + 1]; ++p) {
            int r = up_i[p];
            while (ancestor[r] != -1 && ancestor[r] != j) {
                const int next = ancestor[r];
                ancestor[r] = j;
                r = next;
            }
            if (ancestor[r] == -1) {
                ancestor[r] = j;
                parent[r] = j;
            }
        }
}

// With `count`, the child with the tallest column comes right before its parent, where the two
// can be folded into one supernode.
std::vector<int> postorder(int nn, const std::vector<int>& parent, const std::vector<int>* count) {
    std::vector<int> head(nn, -1), next(nn, -1), post, stack;
    post.reserve(nn);
    if (count)
        for (int j = 0; j < nn; ++j)
            if (int p = parent[j]; p >= 0 && (head[p] < 0 || (*count)[j] >= (*count)[head[p]])) head[p] = j;
    const std::vector<int> tallest = head;
    for (int j = nn - 1; j >= 0; --j)
        if (parent[j] >= 0 && tallest[parent[j]] != j) {
            next[j] = head[parent[j]];
            head[parent[j]] = j;
        }
    for (int root = 0; root < nn; ++root) {
        if (parent[root] >= 0) continue;
        stack.push_back(root);
        while (!stack.empty()) {
            const int j = stack.back();
            const int c = head[j];
            if (c >= 0) {
                head[j] = next[c];
                stack.push_back(c);
            } else {
                post.push_back(j);
                stack.pop_back();
            }
        }
    }
    return post;
}

// Column counts of the factor (diagonal included) by walking each row's subtree of
// the elimination tree. Returns the factorization work, sum of count^2.
double column_counts(int nn, const std::vector<int>& up_p, const std::vector<int>& up_i,
                     const std::vector<int>& parent, std::vector<int>& count) {
    count.assign(nn, 1);
    std::vector<int> mark(nn, -1);
    for (int i = 0; i < nn; ++i) {
        mark[i] = i;
        for (int p = up_p[i]; p < up_p[i + 1]; ++p)
            for (int j = up_i[p]; mark[j] != i; j = parent[j]) {
                mark[j] = i;
                ++count[j];
            }
    }
    double work = 0.0;
    for (int j = 0; j < nn; ++j) work += static_cast<double>(count[j]) * count[j];
    return work;
}

// Approximate minimum degree on a strict-lower graph given as sorted columns
// (cp/ci). Empty on failure.
std::vector<int> amd_order(int nn, const std::vector<int>& cp, const std::vector<int>& ci) {
    // The diagonal is stored on purpose: Eigen's AMD returns the identity for a
    // pattern without one.
    if (ci.size() + static_cast<std::size_t>(nn) > 2000000000ull) return {};
    Eigen::SparseMatrix<double> g(nn, nn);
    g.resizeNonZeros(static_cast<Eigen::Index>(ci.size()) + nn);
    int* op = g.outerIndexPtr();
    int* ip = g.innerIndexPtr();
    for (int c = 0; c < nn; ++c) {
        op[c] = cp[c] + c;
        ip[op[c]] = c;
        std::copy(ci.begin() + cp[c], ci.begin() + cp[c + 1], ip + op[c] + 1);
    }
    op[nn] = cp[nn] + nn;
    std::fill(g.valuePtr(), g.valuePtr() + g.nonZeros(), 1.0);
    Eigen::PermutationMatrix<Eigen::Dynamic, Eigen::Dynamic, int> perm;
    Eigen::AMDOrdering<int> amd;
    amd(g.selfadjointView<Eigen::Lower>(), perm);
    if (perm.size() != nn) return {};
    return std::vector<int>(perm.indices().data(), perm.indices().data() + nn);
}

// Nested dissection by level-structure bisection (George and Liu's automatic nested
// dissection): split a region at a middle level of a breadth-first search from a
// pseudo-peripheral node, number both halves first and the separator last, recurse.
// Small regions are numbered by minimum degree.
std::vector<int> dissection_order(int nn, const std::vector<int>& gp,
                                  const std::vector<int>& gi) {
    // Full symmetric adjacency.
    std::vector<int> xp(static_cast<std::size_t>(nn) + 1, 0), xi(2 * gi.size());
    for (int c = 0; c < nn; ++c)
        for (int p = gp[c]; p < gp[c + 1]; ++p) {
            ++xp[static_cast<std::size_t>(c) + 1];
            ++xp[static_cast<std::size_t>(gi[p]) + 1];
        }
    for (int j = 0; j < nn; ++j) xp[j + 1] += xp[j];
    {
        std::vector<int> cur(xp.begin(), xp.end() - 1);
        for (int c = 0; c < nn; ++c)
            for (int p = gp[c]; p < gp[c + 1]; ++p) {
                xi[cur[c]++] = gi[p];
                xi[cur[gi[p]]++] = c;
            }
    }

    struct Job {
        std::vector<int> verts;
        int lo;  // the region is numbered into order[lo, lo + verts.size())
    };
    std::vector<int> order(nn), region(nn, 0), seen(nn, -1), level(nn, 0), local(nn, 0);
    std::vector<int> queue, level_start, lp, li, nbrs;
    std::vector<Job> stack;
    {
        Job root;
        root.verts.resize(nn);
        for (int v = 0; v < nn; ++v) root.verts[v] = v;
        root.lo = 0;
        stack.push_back(std::move(root));
    }
    int next_region = 1, stamp = 0;

    // Breadth-first search inside region `rid`; fills queue (visit order), level[]
    // and level_start[]. Returns the number of levels.
    const auto bfs = [&](int start, int rid) {
        ++stamp;
        queue.clear();
        level_start.clear();
        queue.push_back(start);
        seen[start] = stamp;
        level[start] = 0;
        std::size_t head = 0;
        int current = -1;
        while (head < queue.size()) {
            const int v = queue[head];
            if (level[v] != current) {
                current = level[v];
                level_start.push_back(static_cast<int>(head));
            }
            ++head;
            for (int p = xp[v]; p < xp[v + 1]; ++p) {
                const int w = xi[p];
                if (region[w] != rid || seen[w] == stamp) continue;
                seen[w] = stamp;
                level[w] = current + 1;
                queue.push_back(w);
            }
        }
        level_start.push_back(static_cast<int>(queue.size()));
        return static_cast<int>(level_start.size()) - 1;
    };

    const auto number_leaf = [&](const Job& job, int rid) {
        const int cnt = static_cast<int>(job.verts.size());
        for (int i = 0; i < cnt; ++i) local[job.verts[i]] = i;
        lp.assign(static_cast<std::size_t>(cnt) + 1, 0);
        li.clear();
        for (int i = 0; i < cnt; ++i) {
            const int v = job.verts[i];
            nbrs.clear();
            for (int p = xp[v]; p < xp[v + 1]; ++p)
                if (region[xi[p]] == rid && local[xi[p]] > i) nbrs.push_back(local[xi[p]]);
            std::sort(nbrs.begin(), nbrs.end());
            li.insert(li.end(), nbrs.begin(), nbrs.end());
            lp[static_cast<std::size_t>(i) + 1] = static_cast<int>(li.size());
        }
        const std::vector<int> leaf = cnt > 2 ? amd_order(cnt, lp, li) : std::vector<int>();
        for (int i = 0; i < cnt; ++i)
            order[job.lo + i] = job.verts[leaf.empty() ? i : leaf[i]];
    };

    while (!stack.empty()) {
        Job job = std::move(stack.back());
        stack.pop_back();
        const int rid = next_region++;
        const int cnt = static_cast<int>(job.verts.size());
        for (int v : job.verts) region[v] = rid;
        if (cnt <= kDissectionLeaf) {
            number_leaf(job, rid);
            continue;
        }
        int levels = bfs(job.verts[0], rid);
        if (static_cast<int>(queue.size()) < cnt) {
            // Disconnected region: the reached component and the rest share nothing.
            Job reached, rest;
            reached.verts = queue;
            reached.lo = job.lo;
            rest.lo = job.lo + static_cast<int>(queue.size());
            for (int v : job.verts)
                if (seen[v] != stamp) rest.verts.push_back(v);
            stack.push_back(std::move(reached));
            stack.push_back(std::move(rest));
            continue;
        }
        // Walk toward a pseudo-peripheral node: restart from a low-degree node of
        // the last level while that deepens the level structure.
        for (int tries = 0; tries < 4; ++tries) {
            int far = queue[level_start[levels - 1]];
            for (int q = level_start[levels - 1]; q < level_start[levels]; ++q)
                if (xp[queue[q] + 1] - xp[queue[q]] < xp[far + 1] - xp[far]) far = queue[q];
            const int deeper = bfs(far, rid);
            if (deeper <= levels) {
                levels = deeper;
                break;
            }
            levels = deeper;
        }
        if (levels < 3) {
            number_leaf(job, rid);
            continue;
        }
        // The separator level: the thinnest one that leaves at least a quarter of
        // the region on each side, else the most balanced one.
        int cut = -1, balanced = 1, best_side = -1;
        for (int l = 1; l + 1 < levels; ++l) {
            const int below = level_start[l], above = cnt - level_start[l + 1];
            const int side = std::min(below, above);
            const int width = level_start[l + 1] - level_start[l];
            if (side > best_side) {
                best_side = side;
                balanced = l;
            }
            if (side * 4 >= cnt &&
                (cut < 0 || width < level_start[cut + 1] - level_start[cut]))
                cut = l;
        }
        if (cut < 0) cut = balanced;
        // Only the cut-level nodes that touch the next level separate anything; the
        // others stay with the lower half.
        Job lower, upper;
        std::vector<int> separator;
        lower.verts.assign(queue.begin(), queue.begin() + level_start[cut]);
        for (int q = level_start[cut]; q < level_start[cut + 1]; ++q) {
            const int v = queue[q];
            bool touches = false;
            for (int p = xp[v]; p < xp[v + 1] && !touches; ++p)
                touches = region[xi[p]] == rid && level[xi[p]] == cut + 1;
            (touches ? separator : lower.verts).push_back(v);
        }
        upper.verts.assign(queue.begin() + level_start[cut + 1], queue.end());
        lower.lo = job.lo;
        upper.lo = job.lo + static_cast<int>(lower.verts.size());
        int at = upper.lo + static_cast<int>(upper.verts.size());
        for (int v : separator) {
            order[at++] = v;
            region[v] = -1;
        }
        stack.push_back(std::move(lower));
        stack.push_back(std::move(upper));
    }
    return order;
}

// ── Dense product kernel: C -= A * B^T ──────────────────────────────────────────
// C is m x n, A is m x r, B is n x r, all column-major. Every flop of a
// factorization beyond the small diagonal blocks goes through here.

void product_sub_portable(double* c, std::ptrdiff_t ldc, int m, int n, const double* a,
                          std::ptrdiff_t lda, const double* b, std::ptrdiff_t ldb, int r) {
    DMap cm(c, m, n, Eigen::OuterStride<>(ldc));
    CMap am(a, m, r, Eigen::OuterStride<>(lda));
    CMap bm(b, n, r, Eigen::OuterStride<>(ldb));
    cm.noalias() -= am * bm.transpose();
}

#ifdef CHUDWARE_SUPERNODAL_X64
// The portable build targets baseline x86-64, where Eigen's product runs two
// doubles per instruction. This kernel is the same product with AVX2 + FMA — four
// doubles and a fused multiply-add — selected at run time on a CPU that has them.
// It is the standard packed, register-blocked layout: A is packed into strips of 8
// rows and B into strips of 6 columns so the inner loop reads both sequentially and
// keeps an 8 x 6 tile of C in registers.
constexpr int kMR = 8, kNR = 6, kKC = 192, kMC = 96;

bool cpu_has_avx2_fma() {
#if defined(_MSC_VER)
    int info[4];
    __cpuid(info, 0);
    if (info[0] < 7) return false;
    __cpuid(info, 1);
    const bool osxsave = (info[2] & (1 << 27)) != 0;
    const bool avx = (info[2] & (1 << 28)) != 0;
    const bool fma = (info[2] & (1 << 12)) != 0;
    if (!osxsave || !avx || !fma) return false;
    if ((_xgetbv(0) & 6) != 6) return false;  // the OS saves ymm state
    __cpuidex(info, 7, 0);
    return (info[1] & (1 << 5)) != 0;
#else
    return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
#endif
}

// tile (8 x 6, column-major, stride ldt) -= Ap (8 x kc, packed) * Bp (kc x 6, packed).
CHUDWARE_AVX2_FN void tile_sub_avx2(int kc, const double* ap, const double* bp, double* t,
                                    std::ptrdiff_t ldt) {
    __m256d c00 = _mm256_setzero_pd(), c10 = c00, c01 = c00, c11 = c00, c02 = c00, c12 = c00;
    __m256d c03 = c00, c13 = c00, c04 = c00, c14 = c00, c05 = c00, c15 = c00;
    for (int p = 0; p < kc; ++p, ap += kMR, bp += kNR) {
        const __m256d a0 = _mm256_loadu_pd(ap), a1 = _mm256_loadu_pd(ap + 4);
        __m256d bj = _mm256_broadcast_sd(bp);
        c00 = _mm256_fmadd_pd(a0, bj, c00);
        c10 = _mm256_fmadd_pd(a1, bj, c10);
        bj = _mm256_broadcast_sd(bp + 1);
        c01 = _mm256_fmadd_pd(a0, bj, c01);
        c11 = _mm256_fmadd_pd(a1, bj, c11);
        bj = _mm256_broadcast_sd(bp + 2);
        c02 = _mm256_fmadd_pd(a0, bj, c02);
        c12 = _mm256_fmadd_pd(a1, bj, c12);
        bj = _mm256_broadcast_sd(bp + 3);
        c03 = _mm256_fmadd_pd(a0, bj, c03);
        c13 = _mm256_fmadd_pd(a1, bj, c13);
        bj = _mm256_broadcast_sd(bp + 4);
        c04 = _mm256_fmadd_pd(a0, bj, c04);
        c14 = _mm256_fmadd_pd(a1, bj, c14);
        bj = _mm256_broadcast_sd(bp + 5);
        c05 = _mm256_fmadd_pd(a0, bj, c05);
        c15 = _mm256_fmadd_pd(a1, bj, c15);
    }
    const __m256d lo[6] = {c00, c01, c02, c03, c04, c05};
    const __m256d hi[6] = {c10, c11, c12, c13, c14, c15};
    for (int j = 0; j < kNR; ++j, t += ldt) {
        _mm256_storeu_pd(t, _mm256_sub_pd(_mm256_loadu_pd(t), lo[j]));
        _mm256_storeu_pd(t + 4, _mm256_sub_pd(_mm256_loadu_pd(t + 4), hi[j]));
    }
    _mm256_zeroupper();
}

void product_sub_avx2(double* c, std::ptrdiff_t ldc, int m, int n, const double* a,
                      std::ptrdiff_t lda, const double* b, std::ptrdiff_t ldb, int r) {
    // Packing only pays once the product is big enough to amortize it.
    if (m < 2 * kMR || n < kNR || r < 8) {
        product_sub_portable(c, ldc, m, n, a, lda, b, ldb, r);
        return;
    }
    const int kc_max = std::min(r, kKC), mc_max = std::min(m, kMC);
    const int n_strips = (n + kNR - 1) / kNR, m_strips_max = (mc_max + kMR - 1) / kMR;
    const std::size_t bp_size = static_cast<std::size_t>(n_strips) * kNR * kc_max;
    const std::size_t ap_size = static_cast<std::size_t>(m_strips_max) * kMR * kc_max;
    double* pack = static_cast<double*>(_mm_malloc((bp_size + ap_size) * sizeof(double), 64));
    if (!pack) {
        product_sub_portable(c, ldc, m, n, a, lda, b, ldb, r);
        return;
    }
    double* const bpack = pack;
    double* const apack = pack + bp_size;
    double edge[kMR * kNR];
    for (int pc = 0; pc < r; pc += kKC) {
        const int kc = std::min(kKC, r - pc);
        for (int js = 0; js < n_strips; ++js) {
            double* dst = bpack + static_cast<std::size_t>(js) * kNR * kc;
            const int j0 = js * kNR, nj = std::min(kNR, n - j0);
            for (int p = 0; p < kc; ++p, dst += kNR) {
                const double* col = b + (pc + p) * ldb + j0;
                int j = 0;
                for (; j < nj; ++j) dst[j] = col[j];
                for (; j < kNR; ++j) dst[j] = 0.0;
            }
        }
        for (int ic = 0; ic < m; ic += kMC) {
            const int mc = std::min(kMC, m - ic);
            const int m_strips = (mc + kMR - 1) / kMR;
            for (int is = 0; is < m_strips; ++is) {
                double* dst = apack + static_cast<std::size_t>(is) * kMR * kc;
                const int i0 = ic + is * kMR, ni = std::min(kMR, m - i0);
                for (int p = 0; p < kc; ++p, dst += kMR) {
                    const double* col = a + (pc + p) * lda + i0;
                    int i = 0;
                    for (; i < ni; ++i) dst[i] = col[i];
                    for (; i < kMR; ++i) dst[i] = 0.0;
                }
            }
            for (int js = 0; js < n_strips; ++js) {
                const int j0 = js * kNR, nj = std::min(kNR, n - j0);
                const double* bp = bpack + static_cast<std::size_t>(js) * kNR * kc;
                for (int is = 0; is < m_strips; ++is) {
                    const int i0 = ic + is * kMR, ni = std::min(kMR, m - i0);
                    const double* ap = apack + static_cast<std::size_t>(is) * kMR * kc;
                    double* tile = c + j0 * ldc + i0;
                    if (ni == kMR && nj == kNR) {
                        tile_sub_avx2(kc, ap, bp, tile, ldc);
                    } else {
                        std::memset(edge, 0, sizeof edge);
                        tile_sub_avx2(kc, ap, bp, edge, kMR);
                        for (int j = 0; j < nj; ++j)
                            for (int i = 0; i < ni; ++i) tile[j * ldc + i] += edge[j * kMR + i];
                    }
                }
            }
        }
    }
    _mm_free(pack);
}
#endif  // CHUDWARE_SUPERNODAL_X64

using ProductSub = void (*)(double*, std::ptrdiff_t, int, int, const double*, std::ptrdiff_t,
                            const double*, std::ptrdiff_t, int);

std::atomic<bool> g_portable_kernel{false};

ProductSub product_sub() {
#ifdef CHUDWARE_SUPERNODAL_X64
    static const bool fast = cpu_has_avx2_fma();
    if (fast && !g_portable_kernel.load(std::memory_order_relaxed)) return product_sub_avx2;
#endif
    return product_sub_portable;
}

// The child update needs only the lower triangle. Store it in column chunks
// of height m, m-kChunk, ... so each dense product still has a constant
// stride. The offset of the one-past-end column is the allocation size.
constexpr std::uint64_t update_column(int m, int col) {
    const std::uint64_t skipped = col - col % kChunk;
    return skipped * (skipped + kChunk) / 2 + col * (m - skipped);
}

// C -= P * Q^T on the lower trapezoid of C (rows x cols, rows >= cols), where P is rows x rank and Q is
// cols x rank: P's first rows themselves, or those with the signs of the pivots. Column chunks are independent.
void lower_update(double* c, std::ptrdiff_t ldc, int rows, int cols, const double* p,
                  std::ptrdiff_t ldp, const double* q, std::ptrdiff_t ldq, int rank, int threads, bool packed = false) {
    const ProductSub product = product_sub();
    const int chunks = (cols + kChunk - 1) / kChunk;
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(dynamic, 1) num_threads(threads) if (threads > 1)
#endif
    for (int cb = 0; cb < chunks; ++cb) {
        const int c0 = cb * kChunk;
        const int nc = std::min(kChunk, cols - c0);
        double* dst = packed ? c + update_column(rows, c0) : c + c0 + c0 * ldc;
        product(dst, packed ? rows - c0 : ldc, rows - c0, nc, p + c0, ldp, q + c0, ldq, rank);
    }
    (void)threads;
}

}  // namespace

struct SupernodalLLT::Inertia {
    std::vector<double> diagonal;  // |a_ii| in elimination order
    std::atomic<int> negative{0};
    std::vector<double> growth;    // of each supernode
    std::vector<double> border_growth;
};

SupernodalLLT::~SupernodalLLT() { reset(); }

void SupernodalLLT::drop_updates(bool all) {
    for (int s = 0; s < supernodes(); ++s)
        for (int ci = cstart_[s]; ci < cstart_[s + 1]; ++ci) {
            double*& update = update_[child_[ci]];
            if (!update || (!all && kept(child_[ci], s))) continue;
            std::free(update);
            update = nullptr;
        }
}

void SupernodalLLT::use_portable_kernel(bool portable) {
    g_portable_kernel.store(portable, std::memory_order_relaxed);
}

void SupernodalLLT::reset() {
    if (!update_.empty()) drop_updates(true);
    update_.clear();
    rest_done_ = false;
    std::free(lx_);
    lx_ = nullptr;
    lx_size_ = 0;
    n_ = nn_ = border_ = 0;
    b_ = 1;
    factored_ = false;
}

bool SupernodalLLT::analyze(const Eigen::SparseMatrix<double>& A, const std::vector<int>& changing, int border) {
    reset();
    if (A.rows() != A.cols() || A.rows() == 0 || !A.isCompressed()) return false;
    if (border < 0 || border >= A.rows() || (border > 0 && !changing.empty())) return false;
    const int n = static_cast<int>(A.cols());
    const int* ap = A.outerIndexPtr();
    const int* ai = A.innerIndexPtr();
    if (!columns_sorted(n, ap, ai)) return false;
    try {
        std::vector<int> gp, gi;
        const int b = node_graph(n, ap, ai, gp, gi);
        if (b == 0) return false;
        const int nn = n / b;
        const int inner = nn - (border + b - 1) / b;
        if (inner < 1) return false;
        std::vector<int> inner_p, inner_i;  // the graph without the border
        if (inner < nn) {
            inner_p.assign(1, 0);
            for (int c = 0; c < inner; ++c) {
                for (int p = gp[c]; p < gp[c + 1] && gi[p] < inner; ++p) inner_i.push_back(gi[p]);
                inner_p.push_back(static_cast<int>(inner_i.size()));
            }
        }
        const auto ordered = [&](const auto& ordering) {
            std::vector<int> all = inner < nn ? ordering(inner, inner_p, inner_i) : ordering(nn, gp, gi);
            for (int node = inner; node < nn && !all.empty(); ++node) all.push_back(node);
            return all;
        };

        // Fill-reducing ordering. order[k] = original node eliminated k-th. Minimum
        // degree is the better local heuristic and nested dissection the better
        // global one; which wins depends on the shape of the part, so on a mesh
        // large enough to matter both are costed symbolically and the cheaper kept.
        std::vector<int> order = ordered(amd_order);
        if (order.empty()) return false;
        std::vector<int> inv(nn), up_p, up_i, parent, count;
        const auto symbolic = [&]() {
            for (int k = 0; k < nn; ++k) inv[order[k]] = k;
            renumbered_lists(nn, gp, gi, inv, true, up_p, up_i);
            elimination_tree(nn, up_p, up_i, parent);
            return column_counts(nn, up_p, up_i, parent, count);
        };
        double work = symbolic();
        // The unknowns that change go last, each order otherwise as it was. That costs fill, and
        // pays when the matrix is factored several times.
        std::vector<char> last(static_cast<std::size_t>(nn), 0);
        for (const int row : changing) {
            if (row < 0 || row >= n) return false;
            last[static_cast<std::size_t>(row / b)] = 1;
        }
        std::vector<int> split;
        double split_work = 0.0, last_work = 0.0;
        const auto try_split = [&]() {
            if (changing.empty()) return;
            const std::vector<int> whole = order;
            std::stable_partition(order.begin(), order.end(),
                                  [&](int node) { return !last[static_cast<std::size_t>(node)]; });
            const double all = symbolic();
            double top = 0.0;
            for (int k = 0; k < nn; ++k)
                if (last[static_cast<std::size_t>(order[k])]) top += static_cast<double>(count[k]) * count[k];
            if (split.empty() || all + (kSolvesExpected - 1) * top <
                                     split_work + (kSolvesExpected - 1) * last_work) {
                split = order;
                split_work = all;
                last_work = top;
            }
            order = whole;
        };
        try_split();
        if (nn >= kDissectionMinNodes) {
            std::vector<int> amd = order;
            order = ordered(dissection_order);
            const double dissected = symbolic();
            try_split();
            if (dissected >= work) {
                order.swap(amd);
            } else {
                work = dissected;
            }
        }
        if (!split.empty() && split_work + (kSolvesExpected - 1) * last_work < kSolvesExpected * work) {
            order.swap(split);
            work = split_work;
        } else {
            std::fill(last.begin(), last.end(), char{0});
            last_work = 0.0;
        }

        // Renumber by the elimination tree's postorder so every subtree — and so
        // every supernode — is a contiguous run of columns.
        symbolic();
        {
            const std::vector<int> post = postorder(nn, parent, last_work > 0.0 ? &count : nullptr);
            std::vector<int> reordered(nn);
            for (int k = 0; k < nn; ++k) reordered[k] = order[post[k]];
            order.swap(reordered);
        }
        symbolic();

        // Supernodes: column j+1 joins column j's supernode when it is j's parent and
        // has exactly j's structure minus j. Unknowns that change never share one with the others.
        const auto is_last = [&](int j) { return last[static_cast<std::size_t>(order[j])] != 0; };
        std::vector<int> sb, se, sc, sn_of(nn);
        for (int j = 0; j < nn; ++j) {
            if (j == 0 || parent[j - 1] != j || count[j - 1] != count[j] + 1 || is_last(j - 1) != is_last(j)) {
                sb.push_back(j);
                se.push_back(j + 1);
                sc.push_back(count[j]);
            } else {
                se.back() = j + 1;
            }
            sn_of[j] = static_cast<int>(sb.size()) - 1;
        }
        const int s0 = static_cast<int>(sb.size());

        // Relaxed amalgamation: fold a supernode into its parent when they are
        // adjacent and the explicit zeros that costs are a small share of the merged
        // block. Wider dense blocks are worth a few stored zeros.
        std::vector<int> merged(s0, -1);
        {
            std::vector<double> zeros(s0, 0.0);
            const auto entries = [](double k, double c) { return k * c - k * (k - 1.0) / 2.0; };
            for (int s = 0; s < s0; ++s) {
                const int pj = parent[se[s] - 1];
                if (pj < 0) continue;
                const int p = sn_of[pj];
                if (se[s] != sb[p] || is_last(sb[s]) != is_last(sb[p])) continue;
                const double ks = se[s] - sb[s], kp = se[p] - sb[p];
                const double cm = ks + sc[p];
                const double em = entries(ks + kp, cm);
                const double z = zeros[s] + zeros[p] + em - entries(ks, sc[s]) - entries(kp, sc[p]);
                const double cols = (ks + kp) * b;
                const double share = z / em;
                bool fold = cols <= 4 || (cols <= 16 && share < 0.8) ||
                            (cols <= 48 && share < 0.1) || share < 0.05;
                // The unknowns that change form a chain of tall fronts, and each hands almost all
                // of itself to the next one, step after step. Fold where the taller columns
                // take less work than that.
                if (!fold && is_last(sb[s])) {
                    const double tall = sc[s], left = tall - ks;
                    fold = ks * b * (cm * cm - tall * tall) < kCopyWork * left * left;
                }
                if (!fold) continue;
                sb[p] = sb[s];
                sc[p] = static_cast<int>(cm);
                zeros[p] = z;
                merged[s] = p;
            }
        }
        std::vector<int> final_id(s0, -1);
        int ns = 0;
        for (int s = 0; s < s0; ++s)
            if (merged[s] < 0) final_id[s] = ns++;
        std::vector<int> sparent(ns, -1), expect_rows(ns), node_sn(nn);
        changes_.assign(static_cast<std::size_t>(ns), 0);
        sfirst_.assign(static_cast<std::size_t>(ns) + 1, 0);
        for (int s = 0; s < s0; ++s) {
            if (merged[s] >= 0) continue;
            const int f = final_id[s];
            sfirst_[f] = sb[s];
            sfirst_[static_cast<std::size_t>(f) + 1] = se[s];
            expect_rows[f] = sc[s] - (se[s] - sb[s]);
            changes_[f] = is_last(sb[s]);
            for (int j = sb[s]; j < se[s]; ++j) node_sn[j] = f;
        }
        for (int f = 0; f < ns; ++f) {
            const int pj = parent[sfirst_[static_cast<std::size_t>(f) + 1] - 1];
            if (pj >= 0) sparent[f] = node_sn[pj];
        }

        // Children lists and tree levels (height above the deepest leaf).
        cstart_.assign(static_cast<std::size_t>(ns) + 1, 0);
        for (int f = 0; f < ns; ++f)
            if (sparent[f] >= 0) ++cstart_[static_cast<std::size_t>(sparent[f]) + 1];
        for (int f = 0; f < ns; ++f) cstart_[f + 1] += cstart_[f];
        child_.resize(static_cast<std::size_t>(cstart_[ns]));
        {
            std::vector<int> cur(cstart_.begin(), cstart_.end() - 1);
            std::vector<int> height(ns, 0);
            int levels = 0;
            for (int f = 0; f < ns; ++f) {
                if (sparent[f] >= 0) {
                    child_[cur[sparent[f]]++] = f;
                    height[sparent[f]] = std::max(height[sparent[f]], height[f] + 1);
                }
                levels = std::max(levels, height[f] + 1);
            }
            level_start_.assign(static_cast<std::size_t>(levels) + 1, 0);
            for (int f = 0; f < ns; ++f) ++level_start_[static_cast<std::size_t>(height[f]) + 1];
            for (int l = 0; l < levels; ++l) level_start_[l + 1] += level_start_[l];
            level_order_.resize(ns);
            std::vector<int> lcur(level_start_.begin(), level_start_.end() - 1);
            for (int f = 0; f < ns; ++f) level_order_[lcur[height[f]]++] = f;
        }

        // Row structure below each supernode: its own columns' entries plus what its
        // children pass up.
        std::vector<int> low_p, low_i;
        renumbered_lists(nn, gp, gi, inv, false, low_p, low_i);
        rstart_.assign(static_cast<std::size_t>(ns) + 1, 0);
        rows_.clear();
        {
            std::vector<int> mark(nn, -1), found;
            for (int f = 0; f < ns; ++f) {
                const int end = sfirst_[static_cast<std::size_t>(f) + 1];
                found.clear();
                const auto take = [&](int r) {
                    if (r >= end && mark[r] != f) {
                        mark[r] = f;
                        found.push_back(r);
                    }
                };
                for (int j = sfirst_[f]; j < end; ++j)
                    for (int p = low_p[j]; p < low_p[j + 1]; ++p) take(low_i[p]);
                for (int ci = cstart_[f]; ci < cstart_[f + 1]; ++ci) {
                    const int c = child_[ci];
                    for (int p = rstart_[c]; p < rstart_[c + 1]; ++p) take(rows_[p]);
                }
                // The counts above predicted this structure; a mismatch means the
                // symbolic phase is inconsistent and the numeric one would scribble.
                if (static_cast<int>(found.size()) != expect_rows[f]) return false;
                std::sort(found.begin(), found.end());
                rows_.insert(rows_.end(), found.begin(), found.end());
                if (rows_.size() > 2000000000ull) return false;
                rstart_[static_cast<std::size_t>(f) + 1] = static_cast<int>(rows_.size());
            }
        }
        place_.resize(rows_.size());
        for (int f = 0; f < ns; ++f) {
            const int first = sfirst_[f], end = sfirst_[f + 1];
            for (int ci = cstart_[f]; ci < cstart_[f + 1]; ++ci) {
                int at = rstart_[f];
                for (int p = rstart_[child_[ci]]; p < rstart_[child_[ci] + 1]; ++p) {
                    const int row = rows_[p];
                    if (row >= end)
                        while (at < rstart_[f + 1] && rows_[at] != row) ++at;
                    if (at == rstart_[f + 1] && row >= end) return false;
                    place_[p] = row < end ? row - first : end - first + at - rstart_[f];
                }
            }
        }

        // Factor layout: one dense (k + m) x k block per supernode.
        lstart_.assign(static_cast<std::size_t>(ns) + 1, 0);
        max_rows_ = 0;
        for (int f = 0; f < ns; ++f) {
            const int64_t k = static_cast<int64_t>(sfirst_[f + 1] - sfirst_[f]) * b;
            const int64_t m = static_cast<int64_t>(rstart_[f + 1] - rstart_[f]) * b;
            if ((k + m) * k > 4000000000LL || k + m > 2000000000LL) return false;
            lstart_[static_cast<std::size_t>(f) + 1] = lstart_[f] + (k + m) * k;
            max_rows_ = std::max(max_rows_, static_cast<int>(m));
        }

        // Where each stored lower-triangle value of A lands in the factor.
        amap_start_.assign(static_cast<std::size_t>(ns) + 1, 0);
        const auto place = [&](int r, int c, int& s, uint32_t& dst) {
            int hi = inv[r / b] * b + r % b, lo = inv[c / b] * b + c % b;
            if (hi < lo) std::swap(hi, lo);
            s = node_sn[lo / b];
            const int first = sfirst_[s] * b;
            const int64_t k = static_cast<int64_t>(sfirst_[s + 1] - sfirst_[s]) * b;
            const int64_t f = k + static_cast<int64_t>(rstart_[s + 1] - rstart_[s]) * b;
            int64_t li;
            if (hi / b < sfirst_[s + 1]) {
                li = hi - first;
            } else {
                const int* rb = rows_.data() + rstart_[s];
                const int* re = rows_.data() + rstart_[s + 1];
                const int* it = std::lower_bound(rb, re, hi / b);
                if (it == re || *it != hi / b) return false;
                li = k + static_cast<int64_t>(it - rb) * b + hi % b;
            }
            dst = static_cast<uint32_t>(li + static_cast<int64_t>(lo - first) * f);
            return true;
        };
        for (int c = 0; c < n; ++c)
            for (int p = static_cast<int>(std::lower_bound(ai + ap[c], ai + ap[c + 1], c) - ai);
                 p < ap[c + 1]; ++p) {
                int s;
                uint32_t dst;
                if (!place(ai[p], c, s, dst)) return false;
                ++amap_start_[static_cast<std::size_t>(s) + 1];
            }
        for (int f = 0; f < ns; ++f) amap_start_[f + 1] += amap_start_[f];
        amap_src_.resize(static_cast<std::size_t>(amap_start_[ns]));
        amap_dst_.resize(static_cast<std::size_t>(amap_start_[ns]));
        {
            std::vector<int64_t> cur(amap_start_.begin(), amap_start_.end() - 1);
            for (int c = 0; c < n; ++c)
                for (int p = static_cast<int>(std::lower_bound(ai + ap[c], ai + ap[c + 1], c) - ai);
                     p < ap[c + 1]; ++p) {
                    int s;
                    uint32_t dst;
                    place(ai[p], c, s, dst);
                    const int64_t at = cur[s]++;
                    amap_src_[static_cast<std::size_t>(at)] = p;
                    amap_dst_[static_cast<std::size_t>(at)] = dst;
                }
        }

        inv_.swap(inv);
        update_.assign(static_cast<std::size_t>(ns), nullptr);
        work_ = work * b * b;
        changing_work_ = last_work > 0.0 ? last_work * b * b : work_;
        n_ = n;
        b_ = b;
        nn_ = nn;
        border_ = border;
        pattern_nnz_ = A.nonZeros();
        lx_size_ = lstart_[ns];
        return true;
    } catch (const std::bad_alloc&) {
        reset();
        throw;
    } catch (const std::exception&) {
        reset();
        return false;
    }
}

bool SupernodalLLT::process_front(int s, const double* ax, int inner_threads, Inertia* inertia) {
    const int b = b_;
    const int k = (sfirst_[s + 1] - sfirst_[s]) * b;
    const int m = (rstart_[s + 1] - rstart_[s]) * b;
    const std::ptrdiff_t f = static_cast<std::ptrdiff_t>(k) + m;
    std::unique_ptr<double, decltype(&std::free)> own(nullptr, &std::free);
    if (inertia) {
        own.reset(static_cast<double*>(std::malloc(sizeof(double) * static_cast<std::size_t>(f) * k)));
        if (!own) throw std::bad_alloc();
    }
    double* blk = inertia ? own.get() : lx_ + lstart_[s];
    std::memset(blk, 0, sizeof(double) * static_cast<std::size_t>(f) * k);
    for (int64_t e = amap_start_[s]; e < amap_start_[s + 1]; ++e)
        blk[amap_dst_[static_cast<std::size_t>(e)]] += ax[amap_src_[static_cast<std::size_t>(e)]];

    double* upd = nullptr;
    if (m > 0) {
        const auto entries = update_column(m, m);
        if (entries > std::numeric_limits<std::size_t>::max() / sizeof(double)) return false;
        upd = static_cast<double*>(std::calloc(static_cast<std::size_t>(entries), sizeof(double)));
        if (!upd) throw std::bad_alloc();
        update_[s] = upd;
    }

    // Extend-add: fold each child's update into this front.
    std::vector<int> loc;
    for (int ci = cstart_[s]; ci < cstart_[s + 1]; ++ci) {
        const int c = child_[ci];
        double* cu = update_[c];
        if (!cu) continue;
        const int mcn = rstart_[c + 1] - rstart_[c];
        const int mc = mcn * b;
        loc.resize(mc);
        for (int t = 0; t < mcn; ++t)
            for (int d = 0; d < b; ++d) loc[t * b + d] = place_[rstart_[c] + t] * b + d;
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) num_threads(inner_threads) if (inner_threads > 1)
#endif
        for (int tc = 0; tc < mc; ++tc) {
            const int lj = loc[tc];
            const double* src = cu + update_column(mc, tc) + tc % kChunk;
            double* dst = lj < k ? blk + static_cast<std::ptrdiff_t>(lj) * f
                                 : upd + update_column(m, lj - k);
            const int first = lj < k ? 0 : lj - (lj - k) % kChunk;
            for (int tr = tc; tr < mc; ++tr) dst[loc[tr] - first] += src[tr - tc];
        }
        if (kept(c, s)) continue;
        std::free(cu);
        update_[c] = nullptr;
    }

    // Partial Cholesky of the front's first k columns, one panel at a time.
    DMap front(blk, f, k, Eigen::OuterStride<>(f));
    Eigen::VectorXd sign = Eigen::VectorXd::Ones(inertia ? k : 0);
    // Rows r0 to r1 of columns c0 to c1 with the signs of their pivots, for the right side of a product.
    Eigen::MatrixXd with_signs;
    const auto signed_rows = [&](int r0, int r1, int c0, int c1, std::ptrdiff_t& ld) -> const double* {
        ld = f;
        if (!inertia || (sign.segment(c0, c1 - c0).array() > 0.0).all()) return blk + r0 + c0 * f;
        with_signs = front.block(r0, c0, r1 - r0, c1 - c0) * sign.segment(c0, c1 - c0).asDiagonal();
        ld = with_signs.outerStride();
        return with_signs.data();
    };
    std::ptrdiff_t ldq = f;
    for (int j0 = 0; j0 < k; j0 += kPanel) {
        const int jb = std::min(kPanel, k - j0);
        const int j1 = j0 + jb;
        auto diag = front.block(j0, j0, jb, jb);
        if (inertia) {
            for (int j = 0; j < jb; ++j) {
                const double pivot = diag(j, j);
                if (pivot == 0.0 || !std::isfinite(pivot)) return false;
                const int rest = jb - j - 1;
                sign(j0 + j) = pivot < 0.0 ? -1.0 : 1.0;
                if (pivot < 0.0) inertia->negative.fetch_add(1, std::memory_order_relaxed);
                diag(j, j) = std::sqrt(std::abs(pivot));
                diag.col(j).tail(rest) *= sign(j0 + j) / diag(j, j);
                for (int c = j + 1; c < jb; ++c)
                    diag.col(c).tail(jb - c) -= sign(j0 + j) * diag(c, j) * diag.col(j).tail(jb - c);
            }
        } else {
            Eigen::LLT<Eigen::Ref<Eigen::MatrixXd>, Eigen::Lower> llt(diag);
            if (llt.info() != Eigen::Success) return false;
        }
        for (int j = 0; j < jb; ++j)
            if (!std::isfinite(diag(j, j))) return false;
        const int below = static_cast<int>(f) - j1;
        if (below == 0) continue;
        // panel = panel * diag^-T, by rows (independent) and in column sub-blocks:
        // solve one sub-block, then eliminate it from the columns to its right. With signs that
        // gives the panel times them, which are taken off below.
        const ProductSub product = product_sub();
        const int row_chunks = (below + kSolveRows - 1) / kSolveRows;
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) num_threads(inner_threads) if (inner_threads > 1)
#endif
        for (int rcix = 0; rcix < row_chunks; ++rcix) {
            const int r0 = j1 + rcix * kSolveRows;
            const int nr = std::min(kSolveRows, static_cast<int>(f) - r0);
            for (int q0 = 0; q0 < jb; q0 += kSolveBlock) {
                const int qb = std::min(kSolveBlock, jb - q0);
                auto rows = front.block(r0, j0 + q0, nr, qb);
                front.block(j0 + q0, j0 + q0, qb, qb)
                    .triangularView<Eigen::Lower>()
                    .transpose()
                    .solveInPlace<Eigen::OnTheRight>(rows);
                const int rest = jb - q0 - qb;
                if (rest > 0)
                    product(blk + r0 + (j0 + q0 + qb) * f, f, nr, rest, blk + r0 + (j0 + q0) * f,
                            f, blk + (j0 + q0 + qb) + (j0 + q0) * f, f, qb);
            }
        }
        if (inertia)
            for (int j = j0; j < j1; ++j)
                if (sign(j) < 0.0) front.col(j).tail(below) *= -1.0;
        if (j1 < k) {
            const double* q = signed_rows(j1, k, j0, j1, ldq);
            lower_update(blk + j1 + j1 * f, f, static_cast<int>(f) - j1, k - j1,
                         blk + j1 + j0 * f, f, q, ldq, jb, inner_threads);
        }
    }
    if (m > 0) {
        const double* q = signed_rows(k, static_cast<int>(f), 0, k, ldq);
        lower_update(upd, m, m, m, blk + k, f, q, ldq, k, inner_threads, true);
    }
    if (inertia) {
        Eigen::VectorXd squares = Eigen::VectorXd::Zero(f);
        for (int j = 0; j < k; ++j) squares.tail(f - j) += front.col(j).tail(f - j).cwiseAbs2();
        double& growth = inertia->growth[static_cast<std::size_t>(s)];
        double& border_growth = inertia->border_growth[static_cast<std::size_t>(s)];
        for (int i = 0; i < f; ++i) {
            const int node = i < k ? sfirst_[s] + i / b : rows_[rstart_[s] + (i - k) / b];
            const double part = squares(i) / inertia->diagonal[static_cast<std::size_t>(node) * b + i % b];
            double& most = part <= 0.0 ? border_growth : growth;  // a row of the border has its entry with a minus
            if (!(std::abs(part) <= most)) most = std::abs(part);
        }
    }
    return true;
}

bool SupernodalLLT::factorize(const Eigen::SparseMatrix<double>& A, int threads) {
    factored_ = rest_done_ = false;
    if (!update_.empty()) drop_updates(true);
    rest_done_ = eliminate(A, threads, false);
    factored_ = rest_done_ && eliminate(A, threads, true);
    return factored_;
}

bool SupernodalLLT::refactorize(const Eigen::SparseMatrix<double>& A, int threads) {
    if (!rest_done_ || std::find(changes_.begin(), changes_.end(), char{1}) == changes_.end())
        return factorize(A, threads);
    factored_ = eliminate(A, threads, true);
    return factored_;
}

int SupernodalLLT::negative_eigenvalues(const Eigen::SparseMatrix<double>& A, double& growth, int threads, double* border_growth) {
    growth = std::numeric_limits<double>::infinity();
    if (border_growth) *border_growth = growth;
    if (n_ == 0 || A.rows() != n_ || std::find(changes_.begin(), changes_.end(), char{1}) != changes_.end()) return -1;
    try {
        Inertia inertia;
        inertia.diagonal.resize(static_cast<std::size_t>(n_));
        inertia.growth.assign(static_cast<std::size_t>(supernodes()), 0.0);
        inertia.border_growth = inertia.growth;
        const Eigen::VectorXd diagonal = A.diagonal();
        for (int i = 0; i < n_; ++i)
            inertia.diagonal[static_cast<std::size_t>(inv_[i / b_]) * b_ + i % b_] = i < n_ - border_ ? std::abs(diagonal(i)) : -std::abs(diagonal(i));
        if (!eliminate(A, threads, false, &inertia)) return -1;
        const auto most = [](const std::vector<double>& parts) {
            double all = 0.0;
            for (const double part : parts)
                if (!(part <= all)) all = part;
            return all;
        };
        growth = most(inertia.growth);
        if (border_growth) *border_growth = most(inertia.border_growth);
        return inertia.negative.load();
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {
        return -1;
    }
}

bool SupernodalLLT::eliminate(const Eigen::SparseMatrix<double>& A, int threads, bool changing, Inertia* inertia) {
    if (n_ == 0 || A.rows() != n_ || A.cols() != n_ || !A.isCompressed() ||
        A.nonZeros() != pattern_nnz_)
        return false;
    if (!lx_ && !inertia) {
        if (static_cast<uint64_t>(lx_size_) >
            std::numeric_limits<std::size_t>::max() / sizeof(double))
            return false;
        lx_ = static_cast<double*>(
            std::malloc(sizeof(double) * static_cast<std::size_t>(std::max<int64_t>(lx_size_, 1))));
        if (!lx_) throw std::bad_alloc();
    }
#ifdef CHUDWARE_HAVE_OPENMP
    if (threads <= 0) threads = omp_get_max_threads();
#else
    threads = 1;
#endif
    threads = std::max(1, threads);

    const int ns = supernodes();
    const double* ax = A.valuePtr();
    std::atomic<bool> failed{false}, no_memory{false};
    const auto is_big = [&](int s) { return threads > 1 && big_front(s, b_); };
    const int levels = static_cast<int>(level_start_.size()) - 1;
    for (int l = 0; l < levels && !failed.load(std::memory_order_relaxed); ++l) {
        const int* list = level_order_.data() + level_start_[l];
        const int count = level_start_[l + 1] - level_start_[l];
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(dynamic, 1) num_threads(threads) if (threads > 1)
#endif
        for (int q = 0; q < count; ++q) {
            const int s = list[q];
            if ((changes_[s] != 0) != changing || is_big(s) || failed.load(std::memory_order_relaxed)) continue;
            bool good = false;
            try {
                good = process_front(s, ax, 1, inertia);
            } catch (const std::bad_alloc&) {  // must not leave the thread
                no_memory.store(true, std::memory_order_relaxed);
            } catch (const std::exception&) {
            }
            if (!good) failed.store(true, std::memory_order_relaxed);
        }
        for (int q = 0; q < count && !failed.load(std::memory_order_relaxed); ++q) {
            const int s = list[q];
            if ((changes_[s] != 0) != changing || !is_big(s)) continue;
            bool good = false;
            try {
                good = process_front(s, ax, threads, inertia);
            } catch (const std::bad_alloc&) {  // must not leave the thread
                no_memory.store(true, std::memory_order_relaxed);
            } catch (const std::exception&) {
            }
            if (!good) failed.store(true, std::memory_order_relaxed);
        }
    }
    drop_updates((failed.load() && !changing) || no_memory.load());
    if (no_memory.load()) throw std::bad_alloc();
    return !failed.load();
}

bool SupernodalLLT::big_front(int s, int b) const {
    const double k = static_cast<double>(sfirst_[s + 1] - sfirst_[s]) * b;
    const double f = k + static_cast<double>(rstart_[s + 1] - rstart_[s]) * b;
    return k * f * f > kBigFrontWork;
}

bool SupernodalLLT::big_block(int s) const { return lstart_[s + 1] - lstart_[s] > kBigBlock; }

// Calls visit(supernode, threads for its own block) for each one after its children, or before them with `down`. Those of
// one level are independent. The largest go one by one, with all threads on their block.
template <class Visit>
void SupernodalLLT::sweep(bool down, const Visit& visit) const {
    int threads = 1;
#ifdef CHUDWARE_HAVE_OPENMP
    if (lx_size_ > kSerialSolve && !omp_in_parallel()) threads = std::max(1, omp_get_max_threads());
#endif
    const int levels = static_cast<int>(level_start_.size()) - 1;
    for (int step = 0; step < levels; ++step) {
        const int l = down ? levels - 1 - step : step;
        const int* list = level_order_.data() + level_start_[l];
        const int count = level_start_[l + 1] - level_start_[l];
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(dynamic, 4) num_threads(threads) if (threads > 1 && count > 1)
#endif
        for (int q = 0; q < count; ++q)
            if (!big_block(list[q])) visit(list[q], 1);
        for (int q = 0; q < count; ++q)
            if (big_block(list[q])) visit(list[q], threads);
    }
}

// Each supernode takes what its children pass up and passes the rest on, as the fronts do, and a large block is worked off
// in pieces of a fixed size. So the order of every sum is the same for any number of threads.
bool SupernodalLLT::lower_solve(const double* in, double* out) const {
    if (!factored_) return false;
    const int b = b_;
    Eigen::VectorXd y(n_);
    for (int node = 0; node < nn_; ++node)
        for (int d = 0; d < b; ++d) y[inv_[node] * b + d] = in[node * b + d];
    Eigen::VectorXd fronts((static_cast<Eigen::Index>(rows_.size()) + nn_) * b);
    const auto front = [&](int s) { return fronts.data() + (static_cast<std::ptrdiff_t>(rstart_[s]) + sfirst_[s]) * b; };
    sweep(false, [&](int s, int threads) {
        const int k = (sfirst_[s + 1] - sfirst_[s]) * b, f = k + (rstart_[s + 1] - rstart_[s]) * b;
        double* x = front(s);
        double* own = y.data() + static_cast<std::ptrdiff_t>(sfirst_[s]) * b;
        std::copy_n(own, k, x);
        std::fill(x + k, x + f, 0.0);
        for (int ci = cstart_[s]; ci < cstart_[s + 1]; ++ci) {
            const int c = child_[ci];
            const double* from = front(c) + (sfirst_[c + 1] - sfirst_[c]) * b;
            for (int p = rstart_[c]; p < rstart_[c + 1]; ++p, from += b)
                for (int d = 0; d < b; ++d) x[place_[p] * b + d] += from[d];
        }
        const CMap block(lx_ + lstart_[s], f, k, Eigen::OuterStride<>(f));
        const bool big = big_block(s);
        const int width = big ? kPanel : k, height = big ? kSolveRows : f;
        for (int j0 = 0; j0 < k; j0 += width) {
            const int jb = std::min(width, k - j0), j1 = j0 + jb, pieces = (f - j1 + height - 1) / height;
            Eigen::Map<Eigen::VectorXd> part(x + j0, jb);
            block.block(j0, j0, jb, jb).triangularView<Eigen::Lower>().solveInPlace(part);
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1 && pieces > 1)
#endif
            for (int piece = 0; piece < pieces; ++piece) {
                const int r0 = j1 + piece * height, nr = std::min(height, f - r0);
                Eigen::Map<Eigen::VectorXd>(x + r0, nr).noalias() -= block.block(r0, j0, nr, jb) * part;
            }
        }
        std::copy_n(x, k, own);
    });
    std::copy(y.data(), y.data() + n_, out);
    return true;
}

bool SupernodalLLT::upper_solve(const double* in, double* out) const {
    if (!factored_) return false;
    const int b = b_;
    Eigen::VectorXd y = Eigen::Map<const Eigen::VectorXd>(in, n_);
    // Taken once and not by each supernode: between threads an allocation that fails could not be reported.
    Eigen::VectorXd fronts((static_cast<Eigen::Index>(rows_.size()) + nn_) * b);
    sweep(true, [&](int s, int threads) {
        const int k = (sfirst_[s + 1] - sfirst_[s]) * b, f = k + (rstart_[s + 1] - rstart_[s]) * b;
        auto x = fronts.segment((static_cast<Eigen::Index>(rstart_[s]) + sfirst_[s]) * b, f);
        double* own = y.data() + static_cast<std::ptrdiff_t>(sfirst_[s]) * b;
        std::copy_n(own, k, x.data());
        double* to = x.data() + k;
        for (int p = rstart_[s]; p < rstart_[s + 1]; ++p, to += b)
            for (int d = 0; d < b; ++d) to[d] = y[rows_[p] * b + d];
        const CMap block(lx_ + lstart_[s], f, k, Eigen::OuterStride<>(f));
        const bool big = big_block(s);
        const int width = big ? kPanel : k, height = big ? kSolveRows : f;
        Eigen::MatrixXd sums;
        for (int j0 = (k - 1) / width * width; j0 >= 0; j0 -= width) {
            const int jb = std::min(width, k - j0), j1 = j0 + jb, pieces = (f - j1 + height - 1) / height;
            sums.setZero(jb, pieces);
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1 && pieces > 1)
#endif
            for (int piece = 0; piece < pieces; ++piece) {
                const int r0 = j1 + piece * height, nr = std::min(height, f - r0);
                sums.col(piece).noalias() += block.block(r0, j0, nr, jb).transpose() * x.segment(r0, nr);
            }
            auto part = x.segment(j0, jb);
            for (int piece = 0; piece < pieces; ++piece) part -= sums.col(piece);
            block.block(j0, j0, jb, jb).transpose().triangularView<Eigen::Upper>().solveInPlace(part);
        }
        std::copy_n(x.data(), k, own);
    });
    for (int node = 0; node < nn_; ++node)
        for (int d = 0; d < b; ++d) out[node * b + d] = y[inv_[node] * b + d];
    return true;
}

bool SupernodalLLT::solve_in_place(double* x) const {
    return lower_solve(x, x) && upper_solve(x, x);
}

uint64_t SupernodalLLT::update_entries_peak(int times) const {
    const int b = b_ * std::max(1, times);
    const auto entries = [&](int s) {
        const int m = (rstart_[s + 1] - rstart_[s]) * b;
        return update_column(m, m);
    };
    uint64_t live = 0, peak = 0;
    const auto freed = [&](int s) {
        for (int ci = cstart_[s]; ci < cstart_[s + 1]; ++ci)
            if (!kept(child_[ci], s)) live -= entries(child_[ci]);
    };
    const int levels = static_cast<int>(level_start_.size()) - 1;
    for (const char pass : {char{0}, char{1}})
        for (int l = 0; l < levels; ++l) {
            const auto each = [&](bool big, const auto& visit) {
                for (int q = level_start_[l]; q < level_start_[l + 1]; ++q) {
                    const int s = level_order_[q];
                    if (changes_[s] == pass && big_front(s, b) == big) visit(s);
                }
            };
            // The small fronts of a level may all allocate before any of them frees a child's update.
            each(false, [&](int s) { live += entries(s); });
            peak = std::max(peak, live);
            each(false, freed);
            // The big ones follow one by one, as in eliminate().
            each(true, [&](int s) {
                live += entries(s);
                peak = std::max(peak, live);
                freed(s);
            });
        }
    return peak;
}

uint64_t SupernodalLLT::count_bytes() const {
    int64_t block = 0;
    for (int s = 0; s < supernodes(); ++s) block = std::max(block, lstart_[s + 1] - lstart_[s]);
    return (update_entries_peak() + 2 * static_cast<uint64_t>(block)) * sizeof(double);  // the second for its signed copy
}

uint64_t SupernodalLLT::factor_bytes() const {
    const auto bytes = [](const auto& v) {
        return static_cast<uint64_t>(v.capacity()) * sizeof(v[0]);
    };
    return static_cast<uint64_t>(lx_size_) * sizeof(double) + bytes(inv_) + bytes(sfirst_) +
           bytes(rstart_) + bytes(rows_) + bytes(place_) + bytes(lstart_) + bytes(cstart_) + bytes(child_) +
           bytes(level_start_) + bytes(level_order_) + bytes(amap_start_) + bytes(amap_src_) +
           bytes(amap_dst_);
}

// Contact springs change at every iteration. A symbolic graph containing all
// candidates connects large parts of the two bodies even when most springs
// carry no stiffness. For the scalar LDLT backend rebuild the AMD graph from
// the nonzero blocks. Each free node contributes three consecutive scalar
// pivots. Process their updates together so the earlier columns of L are
// read once, with one index per 3x3 block.
bool solve_contact_ldlt(const Eigen::SparseMatrix<double>& A, const Eigen::VectorXd& rhs,
                        Eigen::VectorXd& out) try {
    using Block = Eigen::Matrix3d;
    // Pad just the temporary row for vectorized products. The factor itself
    // retains nine doubles per block.
    using Panel = Eigen::Matrix<double, 4, 3>;
    using View = Eigen::Map<const Block, 0, Eigen::OuterStride<>>;
    if (!A.isCompressed() || A.rows() != A.cols() || rhs.size() != A.rows() ||
        A.rows() == 0 || A.rows() % 3 != 0 || A.nonZeros() < A.rows() ||
        A.nonZeros() >= std::numeric_limits<int>::max() || !rhs.allFinite())
        return false;
    const int n = static_cast<int>(A.cols() / 3);
    const int* ap = A.outerIndexPtr();
    const int* ai = A.innerIndexPtr();
    const double* ax = A.valuePtr();
    if (!columns_sorted(3 * n, ap, ai) || !has_triple_blocks(3 * n, ap, ai)) return false;

    // Only read the lower triangle, just as in the original factorization.
    std::vector<int> gp(n + 1), gi, position, diagonal(n);
    for (int c = 0; c < n; ++c) {
        const int j = 3 * c, stride = ap[j + 1] - ap[j];
        if (ap[j + 2] - ap[j + 1] != stride || ap[j + 3] - ap[j + 2] != stride)
            return false;
        const int start = static_cast<int>(std::lower_bound(ai + ap[j], ai + ap[j + 1], j) - ai);
        diagonal[c] = start;
        for (int p = start + 3; p < ap[j + 1]; p += 3) {
            if (ai[p] >= 3 * n) return false;
            const View block(ax + p, Eigen::OuterStride<>(stride));
            if ((block.array() == 0.0).all()) continue;
            gi.push_back(ai[p] / 3);
            position.push_back(p);
        }
        gp[c + 1] = static_cast<int>(gi.size());
    }
    const auto order = amd_order(n, gp, gi);
    if (order.empty()) return false;
    std::vector<int> inv(n), up, ui, parent, count;
    for (int i = 0; i < n; ++i) inv[order[i]] = i;
    renumbered_lists(n, gp, gi, inv, true, up, ui);
    elimination_tree(n, up, ui, parent);
    column_counts(n, up, ui, parent, count);

    // Each input block belongs to the later of its two permuted rows.
    struct Source {
        int col, offset, stride;
        bool transpose;
    };
    std::vector<std::vector<Source>> sources(n);
    std::vector<int> start(n + 1);
    for (int c = 0; c < n; ++c) {
        const int stride = ap[3 * c + 1] - ap[3 * c];
        const int a = inv[c];
        for (int p = gp[c]; p < gp[c + 1]; ++p) {
            const int b = inv[gi[p]];
            sources[std::max(a, b)].push_back({std::min(a, b), position[p], stride, a > b});
        }
        if (count[c] - 1 > std::numeric_limits<int>::max() - start[c]) return false;
        start[c + 1] = start[c] + (count[c] - 1);
    }
    std::vector<int> end = start, rows(start[n]), mark(n, -1), pattern;
    std::vector<Block> L(start[n]), D(n);
    std::vector<Panel> work(n, Panel::Zero());
    Eigen::Matrix3Xd x(3, n);
    for (int i = 0; i < n; ++i) {
        const int c = 3 * order[i];
        Block& d = D[i];
        d = View(ax + diagonal[order[i]], Eigen::OuterStride<>(ap[c + 1] - ap[c]));
        x.col(i) = rhs.segment<3>(c);
        for (const auto& src : sources[i]) {
            work[src.col].topRows<3>() = View(ax + src.offset, Eigen::OuterStride<>(src.stride));
            if (src.transpose) work[src.col].topRows<3>().transposeInPlace();
        }
        // Same reach as column_counts(). Earlier pivots must be applied in
        // elimination order, including fill not present in the input graph.
        pattern.clear();
        mark[i] = i;
        for (int p = up[i]; p < up[i + 1]; ++p)
            for (int k = ui[p]; mark[k] != i; k = parent[k]) {
                mark[k] = i;
                pattern.push_back(k);
            }
        std::sort(pattern.begin(), pattern.end());
        for (const int k : pattern) {
            // The diagonal blocks store unit-lower L below the diagonal
            // and the reciprocals of D on it. z = L(i,k) * D(k).
            Panel& z = work[k];
            const Block& piv = D[k];
            z.col(1) -= piv(1, 0) * z.col(0);
            z.col(2) -= piv(2, 0) * z.col(0) + piv(2, 1) * z.col(1);
            const int last = end[k]++;
            L[last].noalias() = z.topRows<3>() * piv.diagonal().asDiagonal();
            rows[last] = i;
            d.noalias() -= z.topRows<3>() * L[last].transpose();
            x.col(i).noalias() -= L[last] * x.col(k);
            const Panel update = z;
            for (int p = start[k]; p < last; ++p)
                work[rows[p]].noalias() -= update * L[p].transpose();
            z.setZero();
        }
        for (int k = 0; k < 3; ++k) {
            const double pivot = d(k, k);
            if (!(pivot > 0) || !std::isfinite(pivot)) return false;
            d(k, k) = 1.0 / pivot;
            for (int j = k + 1; j < 3; ++j) d(j, k) *= d(k, k);
            for (int j = k + 1; j < 3; ++j)
                for (int r = j; r < 3; ++r)
                    d(r, j) -= d(r, k) * pivot * d(j, k);
        }
        d.triangularView<Eigen::UnitLower>().solveInPlace(x.col(i));
    }
    Eigen::VectorXd result(rhs.size());
    for (int i = n - 1; i >= 0; --i) {
        x.col(i).array() *= D[i].diagonal().array();
        for (int p = start[i]; p < end[i]; ++p)
            x.col(i).noalias() -= L[p].transpose() * x.col(rows[p]);
        D[i].transpose().triangularView<Eigen::UnitUpper>().solveInPlace(x.col(i));
        result.segment<3>(3 * order[i]) = x.col(i);
    }
    if (!result.allFinite()) return false;
    const double residual = (A * result - rhs).stableNorm();
    const double scale = rhs.stableNorm();
    if (!std::isfinite(residual) || !std::isfinite(scale) || residual > 1e-8 * scale)
        return false;
    out.swap(result);
    return true;
} catch (const std::exception&) {
    return false;
}


}  // namespace chudware::sim
